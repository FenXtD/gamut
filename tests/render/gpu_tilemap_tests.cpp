// SPDX-License-Identifier: Apache-2.0
// Tilemaps end to end: a .vtileset asset resolves through the database, painted cells are drawn
// by the sprite batch, and editing the tile set hot-reloads it (Slice 42).
#include "gpu_fixture.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/render/image.hpp"
#include "gamut/render/sprite_batch.hpp"
#include "gamut/runtime/hot_reload.hpp"
#include "gamut/runtime/scene_rendering.hpp"
#include "gamut/tilemap/tilemap.hpp"

#include <chrono>
#include <filesystem>
#include <string>

using namespace gamut;
using gamut::test::channel;
using gamut::test::gpu;
namespace sfs = std::filesystem;

namespace {

void write_text(const sfs::path& file, std::string_view text, int bump_seconds) {
    REQUIRE(fs::write_atomic(file, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())).ok());
    sfs::last_write_time(file, sfs::file_time_type::clock::now() + std::chrono::seconds(bump_seconds));
}

std::string tileset_json(const Uuid& tex, std::string_view collision) {
    return R"({"format":"gamut.tileset","version":1,"texture":")" + tex.to_string() +
           R"(","columns":2,"rows":1,"collision":")" + std::string(collision) + R"("})";
}

struct Frame {
    std::vector<std::uint8_t> px;
    std::uint32_t sprites{0};
};

Frame draw(scene::Scene& s, runtime::GpuAssetCache& cache, const char* name) {
    constexpr std::uint32_t W = 64, H = 64;
    auto& ctx = *gpu().ctx;
    auto& dev = ctx.device();
    auto batch = render::SpriteBatch::create(ctx, rhi::Format::RGBA8_UNORM);
    REQUIRE(batch.ok());
    render::SpriteBatch& sb = *batch.value();
    s.update_transforms();
    sb.begin(math::Mat4::orthographic(-1, 1, -1, 1, -1, 1));
    Frame f;
    f.sprites = runtime::extract_sprites(s, cache, sb);
    auto target = test::make_target(W, H);
    auto cmd = dev.begin_commands();
    REQUIRE(sb.prepare(cmd).ok());
    rhi::RenderPassDesc rp;
    rp.colors.push_back({target, 0, 0, rhi::LoadOp::Clear, rhi::StoreOp::Store, {0, 0, 0, 1}, {}});
    auto pass = cmd.begin_render_pass(rp);
    sb.render(pass, cmd);
    pass.end();
    cmd.submit_and_wait();
    f.px = dev.read_texture(target).value();
    test::save_output(name, W, H, f.px);
    dev.destroy(target);
    return f;
}

} // namespace

TEST_CASE("gpu: tilemap cells draw their tiles and the tile set hot-reloads") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    const sfs::path project = sfs::temp_directory_path() / ("gamut_tilemap_" + Uuid::generate().to_string().substr(0, 8));
    sfs::create_directories(project / "assets" / "tiles");
    // 16x8 tile texture: tile 0 red, tile 1 green.
    render::Image img{.width = 16, .height = 8, .pixels = {}};
    for (std::uint32_t y = 0; y < 8; ++y)
        for (std::uint32_t x = 0; x < 16; ++x) {
            const bool left = x < 8;
            img.pixels.insert(img.pixels.end(), {std::uint8_t(left ? 255 : 0), std::uint8_t(left ? 0 : 255), 0, 255});
        }
    REQUIRE(render::save_png(project / "assets" / "tiles" / "tiles.png", img).ok());
    auto db = assets::AssetDatabase::open(project);
    REQUIRE(db.ok());
    REQUIRE((*db)->import_all().failed == 0);
    const Uuid tex = (*db)->find_path("tiles/tiles.png")->uuid;
    write_text(project / "assets" / "tiles" / "level.vtileset", tileset_json(tex, "solid"), 0);
    (void)(*db)->refresh();
    const auto* rec = (*db)->find_path("tiles/level.vtileset");
    REQUIRE(rec);
    CHECK(rec->kind == assets::AssetKind::Tileset);
    CHECK(std::string_view(assets::to_string(assets::AssetKind::Tileset)) == "tileset");
    CHECK(assets::kind_for_extension(".VTileset") == assets::AssetKind::Tileset);
    const Uuid tsid = rec->uuid;

    runtime::GpuAssetCache cache(*gpu().ctx, db->get());
    tilemap::TilemapSystem tiles(assets::tileset_provider(**db));
    runtime::AssetHotReloader reloader(**db, 0.0);
    scene::Scene s;
    tilemap::register_components();
    const scene::Entity e = s.create("Level");
    s.world().get<scene::Transform>(e)->position = {0, -0.5f, 0};
    auto& m = s.world().add<tilemap::TilemapComponent>(e);
    m.tileset = tsid;
    tilemap::set_tile(m, -1, 0, 0); // red at x in [-1, 0)
    tilemap::set_tile(m, 0, 0, 1);  // green at x in [0, 1)

    tiles.update(s);
    REQUIRE(s.world().get<tilemap::TilemapRuntime>(e)->tileset);
    Frame f = draw(s, cache, "tilemap_two_tiles");
    CHECK(f.sprites == 2);
    const std::uint32_t left = test::pixel(f.px, 64, 16, 32), right = test::pixel(f.px, 64, 48, 32);
    CHECK(channel(left, 0) > 200);
    CHECK(channel(left, 1) < 40);
    CHECK(channel(right, 1) > 200);
    CHECK(channel(right, 0) < 40);
    const std::uint32_t above = test::pixel(f.px, 64, 32, 4); // outside the row: background
    CHECK(channel(above, 0) < 20);
    CHECK(channel(above, 1) < 20);

    // Erasing a cell stops drawing it; swapping tiles swaps colours.
    auto* mm = s.world().get<tilemap::TilemapComponent>(e);
    tilemap::set_tile(*mm, -1, 0, 1);
    tilemap::set_tile(*mm, 0, 0, -1);
    f = draw(s, cache, "tilemap_edited");
    CHECK(f.sprites == 1);
    CHECK(channel(test::pixel(f.px, 64, 16, 32), 1) > 200);
    CHECK(channel(test::pixel(f.px, 64, 48, 32), 1) < 20);

    // Camera culling (ADR-0256): a 100x100 block beside the view adds no sprites...
    for (std::int32_t y = 0; y < 100; ++y)
        for (std::int32_t x = 5; x < 105; ++x) tilemap::set_tile(*mm, x, y, 1);
    f = draw(s, cache, "tilemap_culled");
    CHECK(f.sprites == 1);
    // ...and moving the map over it draws only the cells around the view (local x ~ [49, 51]).
    s.world().get<scene::Transform>(e)->position = {-50, -0.5f, 0};
    f = draw(s, cache, "tilemap_culled_moved");
    CHECK(f.sprites >= 4);
    CHECK(f.sprites <= 25);
    CHECK(channel(test::pixel(f.px, 64, 32, 32), 1) > 200);
    // A view wider than the painted range tests every cell instead of looking up the range.
    s.world().get<scene::Transform>(e)->scale = {0.005f, 0.005f, 1};
    s.world().get<scene::Transform>(e)->position = {0, -0.5f, 0};
    f = draw(s, cache, "tilemap_culled_zoomed_out");
    CHECK(f.sprites == 10001);
    s.world().get<scene::Transform>(e)->scale = {1, 1, 1};
    for (std::int32_t y = 0; y < 100; ++y)
        for (std::int32_t x = 5; x < 105; ++x) tilemap::set_tile(*mm, x, y, -1);
    f = draw(s, cache, "tilemap_edited_again");
    CHECK(f.sprites == 1);

    // Editing the tile set is reported and clears the system's cache.
    CHECK(s.world().get<physics::StaticShapes2DComponent>(e));
    CHECK(reloader.check().empty());
    write_text(project / "assets" / "tiles" / "level.vtileset", tileset_json(tex, "none"), 3);
    const auto changes = reloader.check();
    REQUIRE(changes.tilesets.size() == 1);
    CHECK(changes.tilesets[0] == "tiles/level.vtileset");
    runtime::AssetHotReloader::apply(changes, &cache, nullptr, &tiles);
    tiles.update(s);
    CHECK(s.world().get<tilemap::TilemapRuntime>(e)->tileset->default_collision == tilemap::TileCollision::None);
    CHECK(s.world().get<tilemap::TilemapRuntime>(e)->boxes == 0);

    // A tile set pointing at a missing texture is reported by the database.
    write_text(project / "assets" / "tiles" / "broken.vtileset", tileset_json(Uuid::generate(), "none"), 0);
    (void)(*db)->refresh();
    auto bad = (*db)->load_tileset((*db)->find_path("tiles/broken.vtileset")->uuid);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("broken.vtileset") != std::string::npos);
    std::error_code ec;
    sfs::remove_all(project, ec);
}

// ADR-2685 on the GPU: one tile whose quarters are red, green, blue and white is drawn in each of
// the eight orientations, and every quarter of the screen shows the colour `oriented_uv` says the
// renderer samples there. A few orientations are also spelled out by hand so the CPU reference
// cannot drift together with the shader.
TEST_CASE("gpu: flipped and quarter-turned tiles draw as oriented_uv describes (ADR-2685)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    const sfs::path project = sfs::temp_directory_path() / ("gamut_tileturn_" + Uuid::generate().to_string().substr(0, 8));
    sfs::create_directories(project / "assets");
    // Image quarters (y down): top-left red, top-right green, bottom-left blue, bottom-right white.
    constexpr std::uint32_t kQuarterColours[4] = {0xff0000u, 0x00ff00u, 0x0000ffu, 0xffffffu};
    const auto quarter = [](float u, float v) { return (u < 0.5f ? 0 : 1) + (v < 0.5f ? 0 : 2); };
    render::Image img{.width = 16, .height = 16, .pixels = {}};
    for (std::uint32_t y = 0; y < 16; ++y)
        for (std::uint32_t x = 0; x < 16; ++x) {
            const std::uint32_t c = kQuarterColours[quarter((float(x) + 0.5f) / 16, (float(y) + 0.5f) / 16)];
            img.pixels.insert(img.pixels.end(), {std::uint8_t(c >> 16), std::uint8_t(c >> 8), std::uint8_t(c), 255});
        }
    REQUIRE(render::save_png(project / "assets" / "quarters.png", img).ok());
    auto db = assets::AssetDatabase::open(project);
    REQUIRE(db.ok());
    REQUIRE((*db)->import_all().failed == 0);
    const Uuid tex = (*db)->find_path("quarters.png")->uuid;
    write_text(project / "assets" / "quarters.vtileset",
               R"({"format":"gamut.tileset","version":1,"texture":")" + tex.to_string() +
                   R"(","columns":1,"rows":1,"collision":"none"})",
               0);
    (void)(*db)->refresh();
    const auto* rec = (*db)->find_path("quarters.vtileset");
    REQUIRE(rec);

    runtime::GpuAssetCache cache(*gpu().ctx, db->get());
    tilemap::TilemapSystem tiles(assets::tileset_provider(**db));
    tilemap::register_components();
    scene::Scene s;
    const scene::Entity e = s.create("Turned");
    // One 2x2 cell at the origin fills the [-1, 1] view exactly.
    s.world().get<scene::Transform>(e)->position = {-1, -1, 0};
    {
        auto& added = s.world().add<tilemap::TilemapComponent>(e);
        added.tileset = rec->uuid;
        added.cell_size = {2, 2};
    }

    // Screen quarters in reading order (top-left, top-right, bottom-left, bottom-right); the
    // expected image quarter for each, derived by hand from "mirror, then turn counter-clockwise".
    struct HandCase {
        tilemap::TileOrientation o;
        int expect[4];
    };
    const HandCase hand[] = {
        {{false, false, 0}, {0, 1, 2, 3}}, // as painted
        {{true, false, 0}, {1, 0, 3, 2}},  // mirrored left-right
        {{false, true, 0}, {2, 3, 0, 1}},  // mirrored top-bottom
        {{false, false, 1}, {1, 3, 0, 2}}, // a quarter turn counter-clockwise: top-right goes top-left
        {{false, false, 2}, {3, 2, 1, 0}}, // half turn
        {{false, false, 3}, {2, 0, 3, 1}}, // a quarter turn clockwise
    };
    const std::uint32_t probe_x[4] = {16, 48, 16, 48}, probe_y[4] = {16, 16, 48, 48};
    const auto matches = [](std::uint32_t px, std::uint32_t rgb) {
        for (int ch = 0; ch < 3; ++ch) {
            const std::uint32_t want = (rgb >> (16 - 8 * ch)) & 0xffu;
            const std::uint32_t got = channel(px, ch);
            if (want ? got < 200 : got > 40) return false;
        }
        return true;
    };
    for (std::uint8_t rot = 0; rot < 4; ++rot)
        for (int flips = 0; flips < 4; ++flips) {
            const tilemap::TileOrientation o{(flips & 1) != 0, (flips & 2) != 0, rot};
            // Looked up each time: the system adds components to the entity, which moves it.
            auto* map = s.world().get<tilemap::TilemapComponent>(e);
            REQUIRE(map);
            tilemap::set_tile(*map, 0, 0, 0, o.flip_x, o.flip_y, o.rotation);
            tiles.update(s);
            const std::string name = "tilemap_turned_r" + std::to_string(rot) + "_f" + std::to_string(flips);
            const Frame f = draw(s, cache, name.c_str());
            REQUIRE(f.sprites == 1);
            for (int q = 0; q < 4; ++q) {
                const math::Vec2 src = tilemap::oriented_uv(o, {q % 2 ? 0.75f : 0.25f, q < 2 ? 0.25f : 0.75f});
                const int want = quarter(src.x, src.y);
                const std::uint32_t px = test::pixel(f.px, 64, probe_x[q], probe_y[q]);
                INFO(name, " screen quarter ", q, " pixel ", px);
                CHECK(matches(px, kQuarterColours[want]));
                for (const HandCase& h : hand)
                    if (tilemap::canonical(h.o) == tilemap::canonical(o)) CHECK(want == h.expect[q]);
            }
        }
    std::error_code ec;
    sfs::remove_all(project, ec);
}

// Animated tiles on the GPU (ADR-2704): tile 0 of a red/green tile set plays red for half a second
// and then green; the renderer draws whichever frame the system's clock is on.
TEST_CASE("gpu: animated tiles draw the frame of the tilemap clock (ADR-2704)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    const sfs::path project = sfs::temp_directory_path() / ("gamut_tileanim_" + Uuid::generate().to_string().substr(0, 8));
    sfs::create_directories(project / "assets");
    render::Image img{.width = 16, .height = 8, .pixels = {}};
    for (std::uint32_t y = 0; y < 8; ++y)
        for (std::uint32_t x = 0; x < 16; ++x) {
            const bool left = x < 8;
            img.pixels.insert(img.pixels.end(), {std::uint8_t(left ? 255 : 0), std::uint8_t(left ? 0 : 255), 0, 255});
        }
    REQUIRE(render::save_png(project / "assets" / "tiles.png", img).ok());
    auto db = assets::AssetDatabase::open(project);
    REQUIRE(db.ok());
    REQUIRE((*db)->import_all().failed == 0);
    const Uuid tex = (*db)->find_path("tiles.png")->uuid;
    write_text(project / "assets" / "water.vtileset",
               R"({"format":"gamut.tileset","version":1,"texture":")" + tex.to_string() +
                   R"(","columns":2,"rows":1,"tiles":{"0":{"animation":[{"tile":0,"duration":0.5},{"tile":1,"duration":0.5}]}}})",
               0);
    (void)(*db)->refresh();
    const auto* rec = (*db)->find_path("water.vtileset");
    REQUIRE(rec);

    runtime::GpuAssetCache cache(*gpu().ctx, db->get());
    tilemap::TilemapSystem tiles(assets::tileset_provider(**db));
    tilemap::register_components();
    scene::Scene s;
    const scene::Entity e = s.create("Water");
    s.world().get<scene::Transform>(e)->position = {-1, -1, 0};
    {
        auto& m = s.world().add<tilemap::TilemapComponent>(e);
        m.tileset = rec->uuid;
        m.cell_size = {2, 2};
        tilemap::set_tile(m, 0, 0, 0, true); // flipped: the frame keeps the cell's orientation
    }
    const auto centre_at = [&](double seconds, const char* name) {
        tiles.set_time(seconds);
        tiles.update(s);
        const Frame f = draw(s, cache, name);
        REQUIRE(f.sprites == 1);
        return test::pixel(f.px, 64, 32, 32);
    };
    const std::uint32_t first = centre_at(0.25, "tilemap_anim_first");
    CHECK(channel(first, 0) > 200);
    CHECK(channel(first, 1) < 40);
    const std::uint32_t second = centre_at(0.75, "tilemap_anim_second");
    CHECK(channel(second, 1) > 200);
    CHECK(channel(second, 0) < 40);
    const std::uint32_t looped = centre_at(1.1, "tilemap_anim_looped");
    CHECK(channel(looped, 0) > 200);
    std::error_code ec;
    sfs::remove_all(project, ec);
}
