// SPDX-License-Identifier: Apache-2.0
// Water surfaces (ADR-0095): Gerstner grid, refraction of the opaque scene with Beer-Lambert
// absorption, depth occlusion, frustum culling, the underwater view and the Water component
// through runtime extraction.
#include "gpu_fixture.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/water.hpp"
#include "gamut/render/scene_renderer.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/scene/scene.hpp"

#include <algorithm>
#include <memory>
#include <optional>

using namespace gamut;
using namespace gamut::render;
using gamut::test::channel;
using gamut::test::gpu;

namespace {

constexpr std::uint32_t W = 160, H = 96;

struct Shot {
    std::vector<std::uint8_t> px;
    SceneStats stats;
    [[nodiscard]] std::uint32_t at(std::uint32_t x, std::uint32_t y) const { return test::pixel(px, W, x, y); }
    [[nodiscard]] std::uint32_t center() const { return at(W / 2, H / 2); }
};

RenderSettings flat_settings() {
    RenderSettings s = RenderSettings::preset(QualityTier::Medium);
    s.bloom = false;
    s.fxaa = false;
    s.taa = false;
    s.ssao = false;
    return s;
}

Environment flat_env() {
    Environment env;
    env.sky_zenith = env.sky_horizon = env.ground = {0.3f, 0.3f, 0.3f, 1};
    env.ambient_intensity = 1.0f;
    env.vignette = 0;
    env.tonemap = false;
    env.draw_sky = false;
    env.clear_color = {0, 0, 0, 1};
    return env;
}

const Camera3D kAbove = Camera3D::look_at({0, 3, 4}, {0, -0.5f, 0});

template <typename F>
Shot shoot(SceneRenderer& r, F&& content, const char* save = nullptr, Camera3D cam = kAbove) {
    auto& dev = gpu().ctx->device();
    auto target = test::make_target(W, H);
    r.set_settings(flat_settings());
    DirectionalLight sun;
    sun.direction = {0.3f, -1, -0.2f};
    sun.intensity = 1.5f;
    sun.shadows = false;
    r.begin(cam, sun, flat_env());
    content(r);
    auto cmd = dev.begin_commands();
    REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
    cmd.submit_and_wait();
    Shot out{dev.read_texture(target).value(), r.stats()};
    if (save) test::save_output(save, W, H, out.px);
    dev.destroy(target);
    return out;
}

// A red floor whose top face lies at y = -0.5.
struct Floor {
    GpuMesh cube;
    Material red;
    math::Mat4 model = math::Mat4::trs({0, -1.0f, 0}, {}, {30, 1, 30});
    explicit Floor(GpuContext& ctx) : cube(ctx.create_mesh(make_cube(), "water_floor").value()) {
        red.base_color = {0.9f, 0.1f, 0.1f, 1};
    }
    void submit(SceneRenderer& r) const { r.submit(cube, red, model); }
};

WaterSurface calm(float clarity) {
    WaterSurface w;
    w.center = {0, 0, 0};
    w.half_extent = {20, 20};
    w.clarity = clarity;
    w.foam = 0;
    w.resolution = 64;
    gameplay::WaterComponent c;
    c.wave_height = 0.05f;
    const auto waves = gameplay::water_waves(c, 1.0);
    for (std::size_t i = 0; i < 4; ++i)
        w.waves[i] = {waves[i].direction, waves[i].k, waves[i].amplitude, waves[i].q, waves[i].phase};
    return w;
}

int red_minus_blue(std::uint32_t c) { return static_cast<int>(channel(c, 0)) - static_cast<int>(channel(c, 2)); }

} // namespace

TEST_CASE("gpu water: refracts and tints the floor below, clarity controls absorption") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const Floor floor(ctx);
    const Shot dry = shoot(r, [&](SceneRenderer& rr) { floor.submit(rr); });
    CHECK(dry.stats.water_surfaces == 0);
    REQUIRE(red_minus_blue(dry.center()) > 60);

    const Shot clear = shoot(r, [&](SceneRenderer& rr) {
        floor.submit(rr);
        rr.add_water(calm(50.0f));
    }, "water_clear");
    CHECK(clear.stats.water_surfaces == 1);
    const Shot murky = shoot(r, [&](SceneRenderer& rr) {
        floor.submit(rr);
        rr.add_water(calm(0.05f));
    }, "water_murky");
    CHECK(murky.stats.water_surfaces == 1);
    // Clear water still shows the red floor; murky water hides it behind the deep colour.
    CHECK(red_minus_blue(clear.center()) > 20);
    CHECK(red_minus_blue(murky.center()) < red_minus_blue(clear.center()) - 20);
    CHECK(clear.center() != dry.center());
}

TEST_CASE("gpu water: occluded by geometry in front, culled outside the frustum, visible from below") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const Floor floor(ctx);
    // Behind the camera: culled.
    WaterSurface behind = calm(0.05f);
    behind.center = {0, 0, 60};
    behind.half_extent = {5, 5};
    const Shot culled = shoot(r, [&](SceneRenderer& rr) {
        floor.submit(rr);
        rr.add_water(behind);
    });
    CHECK(culled.stats.water_surfaces == 0);

    // A white block standing in front of the water hides it.
    auto cube = ctx.create_mesh(make_cube(), "water_block").value();
    Material white;
    white.base_color = {0.9f, 0.9f, 0.9f, 1};
    const math::Mat4 block = math::Mat4::trs({0, 1.5f, 2.5f}, {}, {0.6f, 0.6f, 0.6f});
    auto with_block = [&](bool water) {
        return shoot(r, [&](SceneRenderer& rr) {
            floor.submit(rr);
            rr.submit(cube, white, block);
            if (water) rr.add_water(calm(0.05f));
        });
    };
    const Shot a = with_block(false), b = with_block(true);
    // Find the block's projected centre: the brightest pixel row in the column.
    std::uint32_t by = 0;
    int best = -1;
    for (std::uint32_t y = 0; y < H; ++y) {
        const int g = channel(a.at(W / 2, y), 1);
        if (g > best) {
            best = g;
            by = y;
        }
    }
    REQUIRE(best > 120);
    CHECK(a.at(W / 2, by) == b.at(W / 2, by));
    CHECK(a.at(W / 2, H - 6) != b.at(W / 2, H - 6)); // open water near the camera changes

    // Camera under the surface looking up at it: the surface is drawn (two-sided).
    const Shot under = shoot(r, [&](SceneRenderer& rr) {
        floor.submit(rr);
        rr.add_water(calm(5.0f));
    }, "water_under", Camera3D::look_at({0, -0.25f, 2}, {0, 0.5f, -2}));
    CHECK(under.stats.water_surfaces == 1);
}

TEST_CASE("gpu water: a yawed surface lays its grid along its own axes") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const Floor floor(ctx);
    const Shot dry = shoot(r, [&](SceneRenderer& rr) { floor.submit(rr); });
    // A thin murky strip, 0.6 m across and 40 m long, running away from the camera (along Z).
    WaterSurface strip = calm(0.05f);
    strip.half_extent = {0.3f, 20};
    auto wet = [&](float yaw) {
        WaterSurface w = strip;
        w.yaw = yaw;
        return shoot(r, [&](SceneRenderer& rr) {
            floor.submit(rr);
            rr.add_water(w);
        }, yaw == 0.0f ? "water_strip" : "water_strip_yawed");
    };
    // The widest changed row and the tallest changed column against the dry floor.
    auto spans = [&](const Shot& shot) {
        std::uint32_t widest = 0, tallest = 0;
        for (std::uint32_t y = 0; y < H; ++y) {
            std::uint32_t n = 0;
            for (std::uint32_t x = 0; x < W; ++x) n += shot.at(x, y) != dry.at(x, y);
            widest = std::max(widest, n);
        }
        for (std::uint32_t x = 0; x < W; ++x) {
            std::uint32_t n = 0;
            for (std::uint32_t y = 0; y < H; ++y) n += shot.at(x, y) != dry.at(x, y);
            tallest = std::max(tallest, n);
        }
        return std::pair{widest, tallest};
    };
    const Shot along = wet(0.0f), across = wet(1.5707963f);
    CHECK(along.stats.water_surfaces == 1);
    CHECK(across.stats.water_surfaces == 1);
    const auto [along_w, along_h] = spans(along);
    const auto [across_w, across_h] = spans(across);
    // Unturned, the strip is a narrow band down the middle of the view; turned 90 degrees it
    // crosses the whole view and is only a few rows tall.
    CHECK(along_w < W / 3);
    CHECK(across_w > W * 9 / 10);
    CHECK(along_h > across_h * 2);
    CHECK(along.center() != dry.center());

    // Culling uses the turned rectangle: a strip off to the right is culled until it is turned
    // 90 degrees, when its 40 m length reaches back across the view.
    WaterSurface side = strip;
    side.center = {22, 0, 0};
    const Shot culled = shoot(r, [&](SceneRenderer& rr) { rr.add_water(side); });
    CHECK(culled.stats.water_surfaces == 0);
    side.yaw = 1.5707963f;
    const Shot turned = shoot(r, [&](SceneRenderer& rr) { rr.add_water(side); });
    CHECK(turned.stats.water_surfaces == 1);
}

TEST_CASE("gpu water: the sun's cascaded shadows darken the surface (ADR-1349)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const Floor floor(ctx);
    auto cube = ctx.create_mesh(make_cube(), "water_roof").value();
    Material grey;
    grey.base_color = {0.5f, 0.5f, 0.5f, 1};
    // A 3 x 3 m slab 2 m above the water, out of the camera's line to the middle of the view.
    const math::Mat4 roof = math::Mat4::trs({0, 2.0f, 0}, {}, {3, 0.2f, 3});
    // Murky water with a pale body colour, so the sun's share of it shows; no screen-space or
    // planar reflections, so the slab can only change the water through its shadow.
    WaterSurface w = calm(0.05f);
    w.deep_color = {0.6f, 0.6f, 0.6f, 1};
    auto shot = [&](bool with_roof, bool shadows) {
        auto& dev = ctx.device();
        auto target = test::make_target(W, H);
        RenderSettings st = flat_settings();
        st.screen_space_reflections = false;
        st.planar_reflections = false;
        r.set_settings(st);
        DirectionalLight sun;
        sun.direction = {0.0f, -1, -0.05f};
        sun.intensity = 3.0f;
        sun.shadows = shadows;
        r.begin(kAbove, sun, flat_env());
        floor.submit(r);
        if (with_roof) r.submit(cube, grey, roof);
        r.add_water(w);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        Shot out{dev.read_texture(target).value(), r.stats()};
        dev.destroy(target);
        return out;
    };
    auto luma = [](std::uint32_t c) { return channel(c, 0) + channel(c, 1) + channel(c, 2); };
    const Shot open = shot(false, true), shaded = shot(true, true);
    for (const PathFeature& f : r.path_report().features)
        if (f.name == "water" || f.name == "sun_shadows") MESSAGE(f.name << ": " << f.detail);
    const Shot unshadowed = shot(true, false);
    CHECK(shaded.stats.water_surfaces == 1);
    // The middle of the view is water straight under the slab.
    MESSAGE("water luma: open " << luma(open.center()) << ", under the slab " << luma(shaded.center())
                                << ", slab without shadows " << luma(unshadowed.center()));
    CHECK(luma(shaded.center()) + 30 < luma(open.center()));
    CHECK(luma(unshadowed.center()) == doctest::Approx(luma(open.center())).epsilon(0.03));
    // Water the slab does not shade, near the bottom of the view, keeps its light.
    CHECK(luma(shaded.at(W / 2, H - 4)) == doctest::Approx(luma(open.at(W / 2, H - 4))).epsilon(0.03));
    auto reports_shadows = [&] {
        for (const PathFeature& f : r.path_report().features)
            if (f.name == "water") return f.detail.find("sun shadows") != std::string::npos;
        return false;
    };
    for (const PathFeature& f : r.path_report().features)
        if (f.name == "water" || f.name == "sun_shadows") MESSAGE(f.name << ": " << f.detail);
    CHECK_FALSE(reports_shadows()); // the last frame had sun shadows off
    (void)shot(true, true);
    CHECK(reports_shadows());
}

TEST_CASE("gpu water: Water components render through runtime extraction") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    gameplay::register_components();
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    runtime::GpuAssetCache cache(ctx, nullptr);
    scene::Scene s;
    const auto cam = s.create("Camera");
    s.world().add<scene::CameraComponent>(cam);
    s.world().get<scene::Transform>(cam)->position = {0, 3, 4};
    s.world().get<scene::Transform>(cam)->rotation = math::Quat::axis_angle({1, 0, 0}, -0.6f);
    const auto ground = s.create("Ground");
    s.world().get<scene::Transform>(ground)->position = {0, -1, 0};
    s.world().get<scene::Transform>(ground)->scale = {30, 1, 30};
    s.world().add<scene::MeshRendererComponent>(ground).primitive = "cube";
    const auto light = s.create("Sun");
    s.world().add<scene::LightComponent>(light).shadows = false;
    const auto sea = s.create("Sea");
    s.world().add<gameplay::WaterComponent>(sea).clarity = 0.1f;
    gameplay::set_water_time(s, 2.0);

    auto frame = [&]() {
        s.update_transforms();
        runtime::SceneViewSettings settings;
        settings.environment = flat_env();
        const runtime::ExtractStats st = runtime::extract_scene(s, cache, r, settings);
        r.set_settings(flat_settings());
        auto& dev = ctx.device();
        auto target = test::make_target(W, H);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        Shot out{dev.read_texture(target).value(), r.stats()};
        dev.destroy(target);
        return std::pair{st, out};
    };
    const auto [st, shot] = frame();
    CHECK(st.water_surfaces == 1);
    CHECK(shot.stats.water_surfaces == 1);
    s.world().get<gameplay::WaterComponent>(sea)->visible = false;
    const auto [st2, hidden] = frame();
    CHECK(st2.water_surfaces == 0);
    CHECK(hidden.stats.water_surfaces == 0);
    CHECK(hidden.center() != shot.center());
}

TEST_CASE("gpu water: screen-space reflections mirror objects above the surface (ADR-0196)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const Floor floor(ctx);
    auto cube = ctx.create_mesh(make_cube(), "ssr_pillar").value();
    Material green;
    green.base_color = {0.0f, 0.0f, 0.0f, 1};
    green.emissive = {0.1f, 1.0f, 0.1f, 1};
    green.emissive_strength = 3.0f;
    // A glowing pillar standing in murky, mirror-calm water, seen at a grazing angle.
    const math::Mat4 pillar = math::Mat4::trs({0, 1.0f, -6}, {}, {1.5f, 3.0f, 0.6f});
    WaterSurface w = calm(0.05f);
    w.roughness = 0.02f;
    w.refraction = 0.0f;
    for (auto& wave : w.waves) wave.amplitude = 0.0f;
    const Camera3D low = Camera3D::look_at({0, 0.7f, 4}, {0, 0.2f, -6});
    const auto render = [&](RenderSettings s, const char* save) {
        r.set_settings(s);
        auto& dev = gpu().ctx->device();
        auto target = test::make_target(W, H);
        DirectionalLight sun;
        sun.direction = {0.3f, -1, -0.2f};
        sun.intensity = 1.0f;
        sun.shadows = false;
        r.begin(low, sun, flat_env());
        floor.submit(r);
        r.submit(cube, green, pillar);
        r.add_water(w);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        Shot out{dev.read_texture(target).value(), r.stats()};
        test::save_output(save, W, H, out.px);
        dev.destroy(target);
        return out;
    };
    // Pixels of the water (below the pillar's foot on screen) that look green.
    const auto green_water = [&](const Shot& s, std::uint32_t foot) {
        int n = 0;
        for (std::uint32_t y = foot + 2; y < H; ++y)
            for (std::uint32_t x = 0; x < W; ++x) {
                const std::uint32_t c = s.at(x, y);
                // Green, not the sunlit water's own teal (blue at least as strong as green).
                if (channel(c, 1) > 60 && channel(c, 1) > channel(c, 0) + 30 && channel(c, 1) > channel(c, 2) + 20) ++n;
            }
        return n;
    };
    RenderSettings on = flat_settings();
    on.screen_space_reflections = true;
    on.ssr_steps = 32;
    RenderSettings off = on;
    off.screen_space_reflections = false;
    const Shot with = render(on, "water_ssr");
    const auto ssr_state = [&] {
        for (const auto& f : r.path_report().features)
            if (f.name == "ssr") return std::optional<PathState>(f.state);
        return std::optional<PathState>();
    };
    CHECK(ssr_state() == PathState::Reduced); // 32 of Ultra's 48 steps
    const Shot without = render(off, "water_ssr_off");
    // The pillar's lowest visible row: the last row in the centre column that is green without SSR.
    std::uint32_t foot = 0;
    for (std::uint32_t y = 0; y < H; ++y)
        if (channel(without.at(W / 2, y), 1) > 100) foot = y;
    REQUIRE(foot > 0);
    const int lit_on = green_water(with, foot), lit_off = green_water(without, foot);
    const std::uint32_t below = with.at(W / 2, std::min(foot + 6, H - 1)), below_off = without.at(W / 2, std::min(foot + 6, H - 1));
    MESSAGE("pillar foot row " << foot << ": green water pixels with SSR " << lit_on << ", without " << lit_off << "; below foot g "
                               << channel(below, 1) << " vs " << channel(below_off, 1));
    CHECK(lit_off == 0);
    CHECK(lit_on > 100);
    CHECK(channel(below, 1) > channel(below_off, 1) + 40);
    // The pillar itself is unchanged: SSR only touches the water.
    CHECK(with.at(W / 2, foot - 15) == without.at(W / 2, foot - 15));
    CHECK(ssr_state() == PathState::Off); // the last frame had it off
    ctx.destroy(cube);
}

TEST_CASE("gpu water: planar reflections mirror objects off screen and clip what is under water (ADR-0260)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    const Floor floor(ctx);
    auto cube = ctx.create_mesh(make_cube(), "planar_slab").value();
    Material green, blue;
    green.base_color = blue.base_color = {0, 0, 0, 1};
    green.emissive = {0.1f, 1.0f, 0.1f, 1};
    green.emissive_strength = 20.0f;
    blue.emissive = {0.1f, 0.1f, 1.0f, 1};
    blue.emissive_strength = 20.0f;
    // A glowing slab overhead, above the top of the view (so screen-space reflections cannot find
    // it); a glowing block under murky water, which the reflection must not pick up; and a dark post
    // standing in the water whose submerged part lies on the mirrored rays to the slab, so the
    // slab's reflection survives only if the oblique near plane clips everything under the surface.
    Material dark;
    dark.base_color = {0.02f, 0.02f, 0.02f, 1};
    const math::Mat4 slab = math::Mat4::trs({0, 3.25f, -1.25f}, {}, {3.0f, 0.5f, 1.5f});
    const math::Mat4 sunken = math::Mat4::trs({0, -0.3f, 1.0f}, {}, {1.0f, 0.3f, 1.0f});
    const math::Mat4 post = math::Mat4::trs({0, -0.975f, 3.2f}, {}, {6.0f, 2.05f, 0.6f});
    WaterSurface w = calm(0.02f);
    w.roughness = 0.02f;
    w.refraction = 0.0f;
    for (auto& wave : w.waves) wave.amplitude = 0.0f;
    const math::Vec3 eye{0, 1.0f, 4};
    const float pitch = math::radians(15.0f);
    const Camera3D cam = Camera3D::look_at(eye, eye + math::Vec3{0, -std::sin(pitch), -std::cos(pitch)});
    const auto render = [&](RenderSettings s, const char* save) {
        r.set_settings(s);
        auto& dev = gpu().ctx->device();
        auto target = test::make_target(W, H);
        DirectionalLight sun;
        sun.direction = {0.3f, -1, -0.2f};
        sun.intensity = 1.0f;
        sun.shadows = false;
        r.begin(cam, sun, flat_env());
        floor.submit(r);
        r.submit(cube, green, slab);
        r.submit(cube, blue, sunken);
        r.submit(cube, dark, post);
        r.add_water(w);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        Shot out{dev.read_texture(target).value(), r.stats()};
        test::save_output(save, W, H, out.px);
        dev.destroy(target);
        return out;
    };
    const auto count = [&](const Shot& s, int ch) {
        int n = 0;
        for (std::uint32_t y = 0; y < H; ++y)
            for (std::uint32_t x = 0; x < W; ++x) {
                const std::uint32_t c = s.at(x, y);
                const int v = static_cast<int>(channel(c, ch));
                const int others = std::max(static_cast<int>(channel(c, (ch + 1) % 3)), static_cast<int>(channel(c, (ch + 2) % 3)));
                if (v > 60 && v > others + 30) ++n;
            }
        return n;
    };
    const auto planar_feature = [&] {
        const PathFeature* f = r.path_report().find("planar_reflections");
        REQUIRE(f != nullptr);
        return *f;
    };
    RenderSettings on = flat_settings();
    on.screen_space_reflections = true;
    on.planar_reflections = true;
    on.planar_reflection_scale = 0.5f;
    RenderSettings off = on;
    off.planar_reflections = false;

    const Shot with = render(on, "water_planar");
    const PathFeature active = planar_feature();
    const Shot without = render(off, "water_planar_off");
    const PathFeature disabled = planar_feature();
    const int green_on = count(with, 1), green_off = count(without, 1);
    const int blue_on = count(with, 2), blue_off = count(without, 2);
    MESSAGE("green pixels with planar " << green_on << ", SSR only " << green_off << "; blue " << blue_on << " vs " << blue_off
                                        << "; " << active.detail << "; draws " << with.stats.planar_reflection_draws);
    CHECK(green_off == 0);   // the slab is off screen: neither it nor an SSR hit shows
    CHECK(green_on > 150);   // the mirror shows it in the water, past the post's submerged part
    CHECK(blue_on == blue_off); // the sunken block is not reflected
    CHECK(blue_on == 0);
    CHECK(active.state == PathState::Reduced); // half of Ultra's resolution
    CHECK(active.detail.find("80x48") != std::string::npos);
    CHECK(with.stats.planar_reflection_draws == 2); // slab and post; the floor and the sunken block are culled below the plane
    CHECK(without.stats.planar_reflection_draws == 0);
    CHECK(disabled.state == PathState::Off);
    CHECK(disabled.reason == PathReason::QualityTier); // Medium has it off

    // From below the surface there is nothing to mirror.
    const Camera3D under = Camera3D::look_at({0, -0.2f, 4}, {0, -0.2f, -4});
    r.set_settings(on);
    {
        auto& dev = gpu().ctx->device();
        auto target = test::make_target(W, H);
        r.begin(under, DirectionalLight{}, flat_env());
        r.submit(cube, green, slab);
        r.add_water(w);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        dev.destroy(target);
    }
    CHECK(r.stats().planar_reflection_draws == 0);
    CHECK(planar_feature().reason == PathReason::NotNeeded);
    ctx.destroy(cube);
}

TEST_CASE("gpu water: render layers keep a mesh out of the main view or out of reflections (ADR-0282)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    auto cube = ctx.create_mesh(make_cube(), "layer_slab").value();
    Material green;
    green.base_color = {0, 0, 0, 1};
    green.emissive = {0.1f, 1.0f, 0.1f, 1};
    green.emissive_strength = 20.0f;
    // The slab is above the view (only its reflection can show); the block is in plain view.
    const math::Mat4 slab = math::Mat4::trs({0, 3.25f, -1.25f}, {}, {3.0f, 0.5f, 1.5f});
    const math::Mat4 block = math::Mat4::trs({0, 0.6f, -1.0f}, {}, {0.6f, 0.6f, 0.6f});
    WaterSurface w = calm(0.02f);
    w.roughness = 0.02f;
    w.refraction = 0.0f;
    for (auto& wave : w.waves) wave.amplitude = 0.0f;
    const math::Vec3 eye{0, 1.0f, 4};
    const float pitch = math::radians(15.0f);
    const Camera3D cam = Camera3D::look_at(eye, eye + math::Vec3{0, -std::sin(pitch), -std::cos(pitch)});
    RenderSettings on = flat_settings();
    on.screen_space_reflections = false;
    on.planar_reflections = true;
    on.planar_reflection_scale = 0.5f;
    r.set_settings(on);
    const auto render = [&](const Material& slab_mat, const Material* block_mat, const char* save) {
        auto& dev = gpu().ctx->device();
        auto target = test::make_target(W, H);
        DirectionalLight sun;
        sun.shadows = false;
        r.begin(cam, sun, flat_env());
        r.submit(cube, slab_mat, slab);
        if (block_mat) r.submit(cube, *block_mat, block);
        r.add_water(w);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        Shot out{dev.read_texture(target).value(), r.stats()};
        test::save_output(save, W, H, out.px);
        dev.destroy(target);
        return out;
    };
    const auto green_pixels = [&](const Shot& s) {
        int n = 0;
        for (std::uint32_t y = 0; y < H; ++y)
            for (std::uint32_t x = 0; x < W; ++x) {
                const std::uint32_t c = s.at(x, y);
                const int g = static_cast<int>(channel(c, 1));
                if (g > 60 && g > std::max(static_cast<int>(channel(c, 0)), static_cast<int>(channel(c, 2))) + 30) ++n;
            }
        return n;
    };
    Material reflection_only = green, main_only = green;
    reflection_only.reflection_only = true;
    main_only.main_only = true;
    // Baseline: the slab is reflected.
    const Shot all = render(green, nullptr, "water_layer_all");
    // A reflection-only slab is still reflected; a main-only one is not.
    const Shot refl = render(reflection_only, nullptr, "water_layer_reflection_only");
    const Shot main = render(main_only, nullptr, "water_layer_main_only");
    // A reflection-only block in plain view is invisible directly; a main-only block shows.
    const Shot hidden = render(main_only, &reflection_only, "water_layer_block_hidden");
    const Shot shown = render(main_only, &main_only, "water_layer_block_shown");
    MESSAGE("green: all " << green_pixels(all) << ", reflection_only " << green_pixels(refl) << ", main_only "
                          << green_pixels(main) << ", hidden block " << green_pixels(hidden) << ", shown block "
                          << green_pixels(shown));
    CHECK(green_pixels(all) > 150);
    CHECK(green_pixels(refl) == green_pixels(all));
    CHECK(refl.stats.planar_reflection_draws == all.stats.planar_reflection_draws);
    CHECK(green_pixels(main) == 0);
    CHECK(main.stats.planar_reflection_draws == 0);
    // The block glows hard enough to saturate to white when seen directly, so compare bright pixels
    // in the upper half: mostly the direct view puts the block there.
    const auto bright_above = [&](const Shot& s) {
        int n = 0;
        for (std::uint32_t y = 0; y < H / 2; ++y)
            for (std::uint32_t x = 0; x < W; ++x) n += channel(s.at(x, y), 1) > 200 ? 1 : 0;
        return n;
    };
    MESSAGE("bright pixels above the middle: hidden " << bright_above(hidden) << ", shown " << bright_above(shown));
    CHECK(bright_above(shown) > 20);
    CHECK(bright_above(hidden) < bright_above(shown) / 3); // only its reflection near the waterline
    ctx.destroy(cube);
}

TEST_CASE("gpu water: FFT ocean displaces the grid from the uploaded tile and reuses it (ADR-0261)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    ocean::SpectrumDesc desc;
    desc.resolution = 64;
    desc.tile_size = 32;
    desc.wave_height = 2.0f;
    desc.peak_wavelength = 10;
    desc.seed = 5;
    const ocean::Spectrum spectrum(desc);
    auto sea = [&](std::shared_ptr<const ocean::Field> field) {
        WaterSurface w;
        w.center = {0, 0, 0};
        w.half_extent = {20, 20};
        w.clarity = 0.2f;
        w.foam = 0;
        w.resolution = 256;
        w.planar_reflection = false;
        w.ocean = std::move(field);
        return w;
    };
    // Low and level with the surface, outside the volume, looking along it: flat water ends at
    // the horizon row; crests of the spectrum rise above it.
    const Camera3D level = Camera3D::look_at({0, 0.2f, 24}, {0, 0.2f, 0});
    auto above_horizon = [&](const Shot& s) {
        int n = 0;
        for (std::uint32_t y = 0; y + 2 < H / 2; ++y)
            for (std::uint32_t x = 0; x < W; ++x)
                if (channel(s.at(x, y), 0) + channel(s.at(x, y), 1) + channel(s.at(x, y), 2) > 12) ++n;
        return n;
    };
    const Shot flat = shoot(r, [&](SceneRenderer& rr) { rr.add_water(sea(nullptr)); }, "water_ocean_flat", level);
    CHECK(flat.stats.water_surfaces == 1);
    CHECK(flat.stats.ocean_surfaces == 0);
    CHECK(above_horizon(flat) == 0);

    const auto field = std::make_shared<const ocean::Field>(spectrum.evaluate(3.0));
    REQUIRE(field->max_height > 0.5f);
    const Shot wavy = shoot(r, [&](SceneRenderer& rr) { rr.add_water(sea(field)); }, "water_ocean_level", level);
    CHECK(wavy.stats.ocean_surfaces == 1);
    CHECK(wavy.stats.ocean_uploads == 1);
    const int crest_pixels = above_horizon(wavy);
    MESSAGE("water pixels above the rest horizon: " << crest_pixels);
    CHECK(crest_pixels > 50);

    // The same evaluation is not uploaded again; the next one is, and the picture moves.
    const Shot again = shoot(r, [&](SceneRenderer& rr) { rr.add_water(sea(field)); }, nullptr, level);
    CHECK(again.stats.ocean_uploads == 0);
    CHECK(again.px == wavy.px);
    const auto next = std::make_shared<const ocean::Field>(spectrum.evaluate(4.5));
    const Shot moved = shoot(r, [&](SceneRenderer& rr) { rr.add_water(sea(next)); }, nullptr, level);
    CHECK(moved.stats.ocean_uploads == 1);
    CHECK(moved.px != wavy.px);

    // From above, the tile's normals shade the surface: far more variation than flat water.
    auto spread = [](const Shot& s) {
        int lo = 255, hi = 0;
        for (std::uint32_t y = H / 2; y < H; ++y)
            for (std::uint32_t x = 0; x < W; ++x) {
                const int g = channel(s.at(x, y), 1);
                lo = std::min(lo, g);
                hi = std::max(hi, g);
            }
        return hi - lo;
    };
    const Shot top_flat = shoot(r, [&](SceneRenderer& rr) { rr.add_water(sea(nullptr)); });
    const Shot top_wavy = shoot(r, [&](SceneRenderer& rr) { rr.add_water(sea(field)); }, "water_ocean_above");
    MESSAGE("green spread: flat " << spread(top_flat) << ", ocean " << spread(top_wavy));
    CHECK(spread(top_wavy) > spread(top_flat) + 10);
}

TEST_CASE("gpu water: spectrum Water components render their ocean through runtime extraction (ADR-0261)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    gameplay::register_components();
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    runtime::GpuAssetCache cache(ctx, nullptr);
    scene::Scene s;
    const auto cam = s.create("Camera");
    s.world().add<scene::CameraComponent>(cam);
    s.world().get<scene::Transform>(cam)->position = {0, 3, 4};
    s.world().get<scene::Transform>(cam)->rotation = math::Quat::axis_angle({1, 0, 0}, -0.6f);
    const auto light = s.create("Sun");
    s.world().add<scene::LightComponent>(light).shadows = false;
    const auto sea = s.create("Sea");
    auto& w = s.world().add<gameplay::WaterComponent>(sea);
    w.waves = gameplay::WaveModel::Spectrum;
    w.wave_height = 1.0f;
    w.spectrum_tile = 40;
    gameplay::set_water_time(s, 2.0);
    s.update_transforms();
    runtime::SceneViewSettings settings;
    settings.environment = flat_env();
    const runtime::ExtractStats st = runtime::extract_scene(s, cache, r, settings);
    CHECK(st.water_surfaces == 1);
    r.set_settings(flat_settings());
    auto& dev = ctx.device();
    auto target = test::make_target(W, H);
    auto cmd = dev.begin_commands();
    REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
    cmd.submit_and_wait();
    dev.destroy(target);
    CHECK(r.stats().water_surfaces == 1);
    CHECK(r.stats().ocean_surfaces == 1);
    CHECK(r.stats().ocean_uploads == 1);
}

// ---- Mirrors (ADR-0282) ----------------------------------------------------------------------

namespace {

// A dark wall at z = -0.01 .. -0.11 and a 2 x 1.6 m mirror 5 mm in front of it, facing +Z; the
// camera stands 3 m away looking at it, so whatever is behind the camera can only show in the glass.
struct MirrorRoom {
    GpuMesh cube;
    Material wall;
    MirrorSurface mirror;
    Camera3D cam = Camera3D::look_at({0, 1.5f, 3.0f}, {0, 1.5f, 0});
    explicit MirrorRoom(GpuContext& ctx) : cube(ctx.create_mesh(make_cube(), "mirror_room").value()) {
        wall.base_color = {0.02f, 0.02f, 0.02f, 1};
        mirror.center = {0, 1.5f, -0.005f};
        mirror.normal = {0, 0, 1};
        mirror.up = {0, 1, 0};
        mirror.half_extent = {1.0f, 0.8f};
        mirror.tint = {1, 1, 1, 1};
        mirror.reflectance = 1.0f;
        mirror.fallback = {0, 0, 0, 1};
    }
    void submit_wall(SceneRenderer& r) const { r.submit(cube, wall, math::Mat4::trs({0, 1.5f, -0.06f}, {}, {6, 4, 0.1f})); }
};

RenderSettings mirror_settings(bool planar) {
    RenderSettings s = flat_settings();
    s.screen_space_reflections = false;
    s.planar_reflections = planar;
    s.planar_reflection_scale = 1.0f;
    return s;
}

template <typename F>
Shot mirror_shot(SceneRenderer& r, const Camera3D& cam, const RenderSettings& settings, F&& content, const char* save,
                 float sun_intensity = 1.0f, Environment env = flat_env()) {
    auto& dev = gpu().ctx->device();
    auto target = test::make_target(W, H);
    r.set_settings(settings);
    DirectionalLight sun;
    sun.direction = {0.3f, -1, -0.2f};
    sun.intensity = sun_intensity;
    sun.shadows = false;
    r.begin(cam, sun, env);
    content(r);
    auto cmd = dev.begin_commands();
    REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
    cmd.submit_and_wait();
    Shot out{dev.read_texture(target).value(), r.stats()};
    test::save_output(save, W, H, out.px);
    dev.destroy(target);
    return out;
}

int count_dominant(const Shot& s, int ch, int min_value = 60) {
    int n = 0;
    for (std::uint32_t y = 0; y < H; ++y)
        for (std::uint32_t x = 0; x < W; ++x) {
            const std::uint32_t c = s.at(x, y);
            const int v = static_cast<int>(channel(c, ch));
            const int others = std::max(static_cast<int>(channel(c, (ch + 1) % 3)), static_cast<int>(channel(c, (ch + 2) % 3)));
            if (v > min_value && v > others + 30) ++n;
        }
    return n;
}

} // namespace

TEST_CASE("gpu mirror: reflects what is behind the camera, honours render layers and falls back (ADR-0282)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    MirrorRoom room(ctx);
    Material green;
    green.base_color = {0, 0, 0, 1};
    green.emissive = {0.1f, 1.0f, 0.1f, 1};
    green.emissive_strength = 1.0f; // no tone mapping in these tests: stronger saturates to white
    // Behind the camera (z = 5), outside the main view.
    const math::Mat4 behind = math::Mat4::trs({0, 1.5f, 5.0f}, {}, {1.0f, 1.0f, 0.4f});
    const auto scene_with = [&](const Material& m) {
        return [&, m](SceneRenderer& rr) {
            room.submit_wall(rr);
            rr.submit(room.cube, m, behind);
            rr.add_mirror(room.mirror);
        };
    };
    const Shot on = mirror_shot(r, room.cam, mirror_settings(true), scene_with(green), "mirror_on");
    const Shot off = mirror_shot(r, room.cam, mirror_settings(false), scene_with(green), "mirror_off");
    Material vampire = green, ghost = green;
    vampire.main_only = true;
    ghost.reflection_only = true;
    const Shot main_only = mirror_shot(r, room.cam, mirror_settings(true), scene_with(vampire), "mirror_main_only");
    const Shot refl_only = mirror_shot(r, room.cam, mirror_settings(true), scene_with(ghost), "mirror_reflection_only");
    MESSAGE("green in mirror: planar " << count_dominant(on, 1) << ", off " << count_dominant(off, 1) << ", main_only "
                                       << count_dominant(main_only, 1) << ", reflection_only " << count_dominant(refl_only, 1)
                                       << "; draws " << on.stats.planar_reflection_draws);
    CHECK(on.stats.mirror_surfaces == 1);
    CHECK(on.stats.mirror_reflection);
    CHECK(on.stats.planar_reflection_draws >= 1);
    CHECK(count_dominant(on, 1) > 60); // a 1 m block 8 m away through the glass
    CHECK(count_dominant(off, 1) == 0); // fallback colour only
    CHECK_FALSE(off.stats.mirror_reflection);
    CHECK(off.stats.mirror_surfaces == 1);
    CHECK(count_dominant(main_only, 1) == 0);
    CHECK(count_dominant(refl_only, 1) == count_dominant(on, 1));
    const PathFeature* f = r.path_report().find("planar_reflections");
    REQUIRE(f != nullptr);

    // A reflection-only object in plain view (between camera and glass) is not drawn directly,
    // but its mirror image is: the reflection of a block standing at z = 1.5 is smaller than it.
    const math::Mat4 front = math::Mat4::trs({0, 1.5f, 1.5f}, {}, {0.4f, 0.4f, 0.4f});
    const auto in_front = [&](const Material& m) {
        return [&, m](SceneRenderer& rr) {
            room.submit_wall(rr);
            rr.submit(room.cube, m, front);
            rr.add_mirror(room.mirror);
        };
    };
    const Shot direct = mirror_shot(r, room.cam, mirror_settings(false), in_front(green), "mirror_direct");
    const Shot only_reflected = mirror_shot(r, room.cam, mirror_settings(true), in_front(ghost), "mirror_ghost");
    MESSAGE("direct block " << count_dominant(direct, 1) << " px, reflection-only block " << count_dominant(only_reflected, 1) << " px");
    CHECK(count_dominant(direct, 1) > 0);
    CHECK(count_dominant(only_reflected, 1) > 0);
    CHECK(count_dominant(only_reflected, 1) < count_dominant(direct, 1));

    // Seen from behind (the camera on the wall's far side) the mirror is culled.
    const Camera3D back = Camera3D::look_at({0, 1.5f, -3.0f}, {0, 1.5f, 0});
    const Shot behind_glass = mirror_shot(r, back, mirror_settings(true), scene_with(green), "mirror_back");
    CHECK(behind_glass.stats.mirror_surfaces == 0);
    CHECK_FALSE(behind_glass.stats.mirror_reflection);
    ctx.destroy(room.cube);
}

TEST_CASE("gpu mirror: many submitted mirrors draw the nearest ones in view (ADR-0282)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    MirrorRoom room(ctx);
    Material green;
    green.base_color = {0, 0, 0, 1};
    green.emissive = {0.1f, 1.0f, 0.1f, 1};
    green.emissive_strength = 1.0f;
    const math::Mat4 behind = math::Mat4::trs({0, 1.5f, 5.0f}, {}, {1.0f, 1.0f, 0.4f});
    // Thirty small panes far behind the wall, all facing the camera, submitted first: a house
    // with a window in every wall. The near mirror comes last and must still be drawn and own
    // the planar reflection.
    const auto content = [&](SceneRenderer& rr) {
        room.submit_wall(rr);
        rr.submit(room.cube, green, behind);
        for (int i = 0; i < 30; ++i) {
            MirrorSurface pane = room.mirror;
            pane.center = {static_cast<float>(i % 6) - 2.5f, 1.0f + static_cast<float>(i / 6) * 0.4f, -12.0f};
            pane.half_extent = {0.2f, 0.15f};
            rr.add_mirror(pane);
        }
        rr.add_mirror(room.mirror);
    };
    const Shot shot = mirror_shot(r, room.cam, mirror_settings(true), content, "mirror_many");
    MESSAGE("31 submitted: " << shot.stats.mirror_surfaces << " drawn, green " << count_dominant(shot, 1) << " px");
    CHECK(shot.stats.mirror_surfaces == kMaxDrawnMirrors);
    CHECK(shot.stats.mirror_reflection);
    CHECK(count_dominant(shot, 1) > 60);
    ctx.destroy(room.cube);
}

TEST_CASE("gpu mirror: local lights outside the main view light the reflection (ADR-0282)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    MirrorRoom room(ctx);
    Material white;
    white.base_color = {0.9f, 0.9f, 0.9f, 1};
    const math::Mat4 behind = math::Mat4::trs({0, 1.5f, 5.0f}, {}, {1.6f, 1.6f, 0.4f});
    Environment dark = flat_env();
    dark.ambient_intensity = 0.0f;
    const auto scene_with = [&](float intensity) {
        return [&, intensity](SceneRenderer& rr) {
            room.submit_wall(rr);
            rr.submit(room.cube, white, behind);
            rr.add_mirror(room.mirror);
            PointLight p;
            p.position = {0, 1.5f, 4.5f}; // between the camera and the block; its reach (z 3.1..5.9) is all behind the camera
            p.color = {1.0f, 0.2f, 0.2f, 1};
            p.intensity = intensity;
            p.range = 1.4f;
            rr.add_point_light(p);
        };
    };
    const Shot lit = mirror_shot(r, room.cam, mirror_settings(true), scene_with(40.0f), "mirror_lamp_on", 0.0f, dark);
    const Shot unlit = mirror_shot(r, room.cam, mirror_settings(true), scene_with(0.0f), "mirror_lamp_off", 0.0f, dark);
    MESSAGE("red pixels in the mirror: lamp on " << count_dominant(lit, 0, 40) << ", off " << count_dominant(unlit, 0, 40)
                                                 << "; lights " << lit.stats.point_lights);
    CHECK(lit.stats.point_lights == 1); // kept although it lies outside the main frustum
    CHECK(count_dominant(lit, 0, 40) > 200);
    CHECK(count_dominant(unlit, 0, 40) == 0);
    ctx.destroy(room.cube);
}

TEST_CASE("gpu mirror: Mirror components render through runtime extraction (ADR-0282)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    gameplay::register_components();
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    runtime::GpuAssetCache cache(ctx, nullptr);
    scene::Scene s;
    const auto cam = s.create("Camera");
    s.world().add<scene::CameraComponent>(cam);
    s.world().get<scene::Transform>(cam)->position = {0, 1.5f, 3};
    const auto light = s.create("Sun");
    s.world().add<scene::LightComponent>(light).shadows = false;
    const auto glass = s.create("Mirror");
    s.world().get<scene::Transform>(glass)->position = {0, 1.5f, 0};
    s.world().get<scene::Transform>(glass)->scale = {2, 2, 1};
    s.world().add<gameplay::MirrorComponent>(glass).size = {1.0f, 0.8f};
    const auto ghost = s.create("Ghost");
    s.world().get<scene::Transform>(ghost)->position = {0, 1.5f, 5};
    auto& mr = s.world().add<scene::MeshRendererComponent>(ghost);
    mr.primitive = "cube";
    mr.layer = scene::RenderLayer::ReflectionOnly;
    const auto frame = [&]() {
        s.update_transforms();
        runtime::SceneViewSettings settings;
        settings.environment = flat_env();
        const runtime::ExtractStats st = runtime::extract_scene(s, cache, r, settings);
        r.set_settings(mirror_settings(true));
        auto& dev = ctx.device();
        auto target = test::make_target(W, H);
        auto cmd = dev.begin_commands();
        REQUIRE(r.render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
        cmd.submit_and_wait();
        Shot out{dev.read_texture(target).value(), r.stats()};
        dev.destroy(target);
        return std::pair{st, out};
    };
    const auto [st, shot] = frame();
    CHECK(st.mirrors == 1);
    CHECK(shot.stats.mirror_surfaces == 1);
    CHECK(shot.stats.mirror_reflection);
    CHECK(shot.stats.planar_reflection_draws == 1); // the reflection-only cube
    s.world().get<gameplay::MirrorComponent>(glass)->visible = false;
    const auto [st2, hidden] = frame();
    CHECK(st2.mirrors == 0);
    CHECK(hidden.stats.mirror_surfaces == 0);
}

TEST_CASE("gpu peripheral visibility: hidden when looked at, dithered in towards the edge of view (ADR-0284)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    auto& ctx = *gpu().ctx;
    auto sr = SceneRenderer::create(ctx);
    REQUIRE(sr.ok());
    SceneRenderer& r = *sr.value();
    MirrorRoom room(ctx);
    Material green;
    green.base_color = {0, 0, 0, 1};
    green.emissive = {0.1f, 1.0f, 0.1f, 1};
    green.emissive_strength = 1.0f;
    Material intruder = green;
    intruder.peripheral_inner_deg = 10.0f;
    intruder.peripheral_outer_deg = 30.0f;
    const math::Vec3 eye{0, 1.5f, 3.0f};
    const math::Mat4 block = math::Mat4::trs({0, 1.5f, 0.5f}, {}, {0.4f, 0.4f, 0.4f});
    // The camera turns away from the block by `deg` (yaw), so the block sits `deg` off centre.
    const auto view = [&](float deg) {
        const float a = math::radians(deg);
        return Camera3D::look_at(eye, eye + math::Vec3{std::sin(a), 0, -std::cos(a)});
    };
    const auto scene_with = [&](const Material& m) {
        return [&, m](SceneRenderer& rr) {
            room.submit_wall(rr);
            rr.submit(room.cube, m, block);
        };
    };
    const RenderSettings settings = mirror_settings(false);
    // Summed green excess, so a dithered pixel that shows darker green through the holes weighs less.
    const auto green_energy = [](const Shot& sh) {
        long n = 0;
        for (std::uint32_t y = 0; y < H; ++y)
            for (std::uint32_t x = 0; x < W; ++x) {
                const std::uint32_t c = sh.at(x, y);
                n += std::max(0, int(channel(c, 1)) - std::max(int(channel(c, 0)), int(channel(c, 2))));
            }
        return n;
    };
    long ref[3] = {}, got[3] = {};
    Shot shots[3] = {mirror_shot(r, view(0), settings, scene_with(intruder), "peripheral_0"),
                     mirror_shot(r, view(20), settings, scene_with(intruder), "peripheral_20"),
                     mirror_shot(r, view(35), settings, scene_with(intruder), "peripheral_35")};
    const float angles[3] = {0, 20, 35};
    for (int i = 0; i < 3; ++i) {
        ref[i] = green_energy(mirror_shot(r, view(angles[i]), settings, scene_with(green), "peripheral_ref"));
        got[i] = green_energy(shots[i]);
    }
    MESSAGE("green energy (peripheral / plain): 0 deg " << got[0] << "/" << ref[0] << ", 20 deg " << got[1] << "/" << ref[1]
                                                     << ", 35 deg " << got[2] << "/" << ref[2]);
    CHECK(ref[0] > 10000);
    CHECK(got[0] == 0);
    CHECK(shots[0].stats.peripheral_hidden == 1);
    CHECK(ref[1] > 10000);
    CHECK(got[1] > ref[1] * 3 / 10);
    CHECK(got[1] < ref[1] * 7 / 10); // about half the light at the middle of the band
    CHECK(shots[1].stats.peripheral_faded == 1);
    CHECK(ref[2] > 10000);
    CHECK(got[2] == ref[2]);
    CHECK(shots[2].stats.peripheral_hidden == 0);
    CHECK(shots[2].stats.peripheral_faded == 0);
    ctx.destroy(room.cube);
}
