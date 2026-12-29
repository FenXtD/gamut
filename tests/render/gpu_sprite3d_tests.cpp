// SPDX-License-Identifier: Apache-2.0
// Sprites in 3D views (ADR-0265): SpriteComponents become depth-tested cards in the scene, with
// the texture region and flips applied, alpha cutout, camera-facing modes and sun shadows.
#include "gpu_fixture.hpp"
#include "gamut/render/image.hpp"
#include "gamut/runtime/scene_rendering.hpp"

#include <chrono>
#include <filesystem>
#include <thread>

using namespace gamut;
using namespace gamut::scene;
using gamut::test::channel;
using gamut::test::gpu;
using gamut::test::pixel;
namespace sfs = std::filesystem;

namespace {
constexpr std::uint32_t W = 128, H = 96;
constexpr std::uint32_t kRed = 0xff0000ffu, kGreen = 0xff00ff00u;

struct SpriteScene {
    fs::Path project;
    std::unique_ptr<assets::AssetDatabase> db;
    Uuid checker;
    Scene scene;
    Entity camera, card;

    SpriteScene() {
        project = sfs::temp_directory_path() / ("gamut_sprite3d_" + Uuid::generate().to_string().substr(0, 8));
        sfs::create_directories(project / "assets");
        // 2x2 checker: red top-left and bottom-right, green top-right and bottom-left.
        auto png = render::encode_png(render::make_checker(16, 2, kRed, kGreen));
        REQUIRE(png.ok());
        REQUIRE(fs::write_atomic(project / "assets" / "checker.png", *png).ok());
        auto opened = assets::AssetDatabase::open(project);
        REQUIRE(opened.ok());
        db = std::move(opened).value();
        checker = db->find_path("checker.png")->uuid;
        (void)db->import_all();

        camera = scene.create("Camera");
        scene.world().get<Transform>(camera)->position = {0, 0, 5}; // looking down -Z
        scene.world().add<CameraComponent>(camera).fov_y_degrees = 40.0f;
        card = scene.create("Card");
        auto& sp = scene.world().add<SpriteComponent>(card);
        sp.size = {2, 2};
        sp.tint = {1, 0, 0, 1};
        sp.unlit = true;
        scene.update_transforms();
    }
    ~SpriteScene() {
        db.reset();
        std::error_code ec;
        sfs::remove_all(project, ec);
    }
    SpriteComponent& sprite() { return *scene.world().get<SpriteComponent>(card); }
};

std::vector<std::uint8_t> draw(SpriteScene& s, runtime::GpuAssetCache& cache, runtime::ExtractStats* out = nullptr,
                               const char* name = "sprite3d") {
    auto& dev = gpu().ctx->device();
    auto sr = render::SceneRenderer::create(*gpu().ctx);
    REQUIRE(sr.ok());
    auto target = test::make_target(W, H);
    s.scene.update_transforms();
    // Textures load in the background: draw until nothing is pending.
    runtime::ExtractStats stats;
    for (int i = 0; i < 200; ++i) {
        stats = runtime::extract_scene(s.scene, cache, **sr, {});
        if (stats.loading_assets == 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (out) *out = stats;
    auto cmd = dev.begin_commands();
    REQUIRE((*sr)->render(cmd, target, W, H, rhi::Format::RGBA8_UNORM).ok());
    cmd.submit_and_wait();
    auto px = dev.read_texture(target);
    REQUIRE(px.ok());
    test::save_output(name, W, H, *px);
    dev.destroy(target);
    return std::move(px).value();
}

bool reddish(std::uint32_t p) { return channel(p, 0) > 120 && channel(p, 0) > channel(p, 1) + 60; }
bool greenish(std::uint32_t p) { return channel(p, 1) > 120 && channel(p, 1) > channel(p, 0) + 60; }
} // namespace

TEST_CASE("gpu sprites in 3D: cards, facing modes, texture regions and cutout (ADR-0265)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    SpriteScene s;
    runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());

    // A plain red card fills the middle of the view; the edges stay sky.
    runtime::ExtractStats stats;
    auto px = draw(s, cache, &stats);
    CHECK(stats.sprites == 1);
    CHECK(reddish(pixel(px, W, W / 2, H / 2)));
    CHECK_FALSE(reddish(pixel(px, W, 2, 2)));

    // Turned 90 degrees about Y, a fixed card is edge-on and vanishes; Upright turns it back.
    s.scene.world().get<Transform>(s.card)->rotation = math::Quat::axis_angle({0, 1, 0}, math::radians(90.0f));
    px = draw(s, cache);
    CHECK_FALSE(reddish(pixel(px, W, W / 2 - 10, H / 2)));
    s.sprite().billboard = SpriteComponent::Billboard::Upright;
    px = draw(s, cache);
    CHECK(reddish(pixel(px, W, W / 2 - 10, H / 2)));
    // Full facing follows a camera looking down at the card from above.
    s.sprite().billboard = SpriteComponent::Billboard::Full;
    s.scene.world().get<Transform>(s.camera)->position = {0, 5, 0};
    s.scene.world().get<Transform>(s.camera)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-90.0f));
    px = draw(s, cache);
    CHECK(reddish(pixel(px, W, W / 2, H / 2)));
    s.scene.world().get<Transform>(s.camera)->position = {0, 0, 5};
    s.scene.world().get<Transform>(s.camera)->rotation = {};
    s.scene.world().get<Transform>(s.card)->rotation = {};
    s.sprite().billboard = SpriteComponent::Billboard::None;

    // Textured: top-left is red and top-right green; flip_x swaps them; a uv region of the
    // top-left quadrant makes the whole card red.
    s.sprite().texture_asset = s.checker;
    s.sprite().tint = {1, 1, 1, 1};
    const std::uint32_t lx = W / 2 - 12, rx = W / 2 + 12, ty = H / 2 - 12;
    px = draw(s, cache, &stats, "sprite3d_textured");
    CHECK(stats.missing_assets == 0);
    CHECK(reddish(pixel(px, W, lx, ty)));
    CHECK(greenish(pixel(px, W, rx, ty)));
    s.sprite().flip_x = true;
    px = draw(s, cache);
    CHECK(greenish(pixel(px, W, lx, ty)));
    CHECK(reddish(pixel(px, W, rx, ty)));
    s.sprite().flip_x = false;
    s.sprite().uv = {0, 0, 0.5f, 0.5f};
    px = draw(s, cache);
    CHECK(reddish(pixel(px, W, lx, ty)));
    CHECK(reddish(pixel(px, W, rx, ty + 24)));
    s.sprite().uv = {0, 0, 1, 1};

    // A rotated region (ADR-1523): the texture holds the upright image red, green / blue, white a
    // quarter turn clockwise (blue, red / white, green); the card shows it upright, and flip_x
    // mirrors the upright image.
    {
        render::Image img;
        img.width = img.height = 16; // four 8x8 quadrants, so filtering does not blend them
        const std::uint8_t quads[4][4] = {{0, 0, 255, 255}, {255, 0, 0, 255}, {255, 255, 255, 255}, {0, 255, 0, 255}};
        for (std::uint32_t y = 0; y < 16; ++y)
            for (std::uint32_t x = 0; x < 16; ++x) {
                const auto& q = quads[(y / 8) * 2 + x / 8];
                img.pixels.insert(img.pixels.end(), q, q + 4);
            }
        auto png = render::encode_png(img);
        REQUIRE(png.ok());
        REQUIRE(fs::write_atomic(s.project / "assets" / "rotated.png", *png).ok());
        (void)s.db->refresh();
        (void)s.db->import_all();
        const auto* rec = s.db->find_path("rotated.png");
        REQUIRE(rec);
        s.sprite().texture_asset = rec->uuid;
        s.sprite().uv_rotated = true;
        const auto blueish = [](std::uint32_t p) { return channel(p, 2) > 120 && channel(p, 0) < 100 && channel(p, 1) < 100; };
        const std::uint32_t by = H / 2 + 12;
        px = draw(s, cache, nullptr, "sprite3d_rotated");
        CHECK(reddish(pixel(px, W, lx, ty)));
        CHECK(greenish(pixel(px, W, rx, ty)));
        CHECK(blueish(pixel(px, W, lx, by)));
        s.sprite().flip_x = true;
        px = draw(s, cache, nullptr, "sprite3d_rotated_flip_x");
        CHECK(greenish(pixel(px, W, lx, ty)));
        CHECK(reddish(pixel(px, W, rx, ty)));
        CHECK(blueish(pixel(px, W, rx, by)));
        s.sprite().flip_x = false;
        s.sprite().flip_y = true;
        px = draw(s, cache, nullptr, "sprite3d_rotated_flip_y");
        CHECK(blueish(pixel(px, W, lx, ty)));
        CHECK(reddish(pixel(px, W, lx, by)));
        s.sprite().flip_y = false;
        s.sprite().uv_rotated = false;
        s.sprite().texture_asset = s.checker;
    }

    // The pivot moves the card: pivot (0.5, 0) puts its bottom edge on the entity, so the
    // middle of the view now shows the card's lower half and the area below is empty.
    s.sprite().pivot = {0.5f, 0.0f};
    px = draw(s, cache);
    CHECK_FALSE(reddish(pixel(px, W, lx, H / 2 + 20)));
    CHECK_FALSE(greenish(pixel(px, W, lx, H / 2 + 20)));
    s.sprite().pivot = {0.5f, 0.5f};

    // Alpha cutout: a tint more transparent than the cutoff removes the card.
    s.sprite().tint = {1, 1, 1, 0.3f};
    px = draw(s, cache);
    CHECK_FALSE(reddish(pixel(px, W, lx, ty)));
    cache.clear();
}

TEST_CASE("gpu sprites in 3D: lit cards cast sun shadows on 3D ground (ADR-0265)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    SpriteScene s;
    runtime::GpuAssetCache cache(*gpu().ctx, s.db.get());
    // Look straight down at a white floor with a lit sprite card floating above it.
    auto& cam = *s.scene.world().get<Transform>(s.camera);
    cam.position = {0, 8, 0};
    cam.rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-90.0f));
    const Entity floor = s.scene.create("Floor");
    s.scene.world().get<Transform>(floor)->scale = {20, 1, 20};
    auto& mr = s.scene.world().add<MeshRendererComponent>(floor);
    mr.primitive = "plane";
    const Entity sun = s.scene.create("Sun");
    // Light travelling down and towards -Z at 45 degrees: the shadow of a card 2 m up lands 2 m
    // towards -Z, which is towards the top of this view (the camera's up is -Z).
    s.scene.world().get<Transform>(sun)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-45.0f));
    auto& light = s.scene.world().add<LightComponent>(sun);
    light.type = LightComponent::Type::Directional;
    light.intensity = 4.0f;
    light.shadows = true;
    // A card lying flat (rotated -90 degrees about X so it faces up), 2 m above the floor.
    s.scene.world().get<Transform>(s.card)->position = {0, 2, 0};
    s.scene.world().get<Transform>(s.card)->rotation = math::Quat::axis_angle({1, 0, 0}, math::radians(-90.0f));
    s.sprite().size = {1.2f, 1.2f};
    s.sprite().unlit = false;
    s.sprite().tint = {0.2f, 0.2f, 1.0f, 1};
    // Mean brightness of a patch of floor where the shadow should fall.
    const auto patch = [](const std::vector<std::uint8_t>& px, std::uint32_t cy) {
        double sum = 0;
        for (std::uint32_t y = cy - 3; y <= cy + 3; ++y)
            for (std::uint32_t x = W / 2 - 3; x <= W / 2 + 3; ++x) {
                const auto p = pixel(px, W, x, y);
                sum += channel(p, 0) + channel(p, 1) + channel(p, 2);
            }
        return sum / 49.0;
    };
    // 8 m up with a 40 degree view: about 16.5 px per metre on the floor, so 2 m is ~33 px.
    const std::uint32_t shadow_row = H / 2 - 30;
    const auto with = draw(s, cache, nullptr, "sprite3d_shadow");
    s.sprite().cast_shadows = false;
    const auto without = draw(s, cache, nullptr, "sprite3d_noshadow");
    CHECK(patch(with, shadow_row) < patch(without, shadow_row) * 0.8);
    // Far from the shadow the floor is unchanged.
    CHECK(patch(with, H - 6) == doctest::Approx(patch(without, H - 6)).epsilon(0.02));
    cache.clear();
}
