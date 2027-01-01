// SPDX-License-Identifier: Apache-2.0
// Packed sprite atlases (ADR-0496): .vsheet version 2, Aseprite/TexturePacker JSON import and
// the skyline rectangle packer.
#include "gamut/animation/animation.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <algorithm>
#include <format>
#include <ostream>
#include <random>

using namespace gamut;
using namespace gamut::animation;

namespace {

json::Value parse(std::string_view text) {
    auto doc = json::parse(text);
    REQUIRE(doc.ok());
    return *doc;
}

// What Aseprite writes for "Export Sprite Sheet" (array form) with three tags.
constexpr std::string_view kAseprite = R"({
  "frames": [
    { "filename": "hero 0.aseprite", "frame": { "x": 0, "y": 0, "w": 16, "h": 24 }, "rotated": false, "trimmed": false,
      "spriteSourceSize": { "x": 0, "y": 0, "w": 16, "h": 24 }, "sourceSize": { "w": 16, "h": 24 }, "duration": 100 },
    { "filename": "hero 1.aseprite", "frame": { "x": 16, "y": 0, "w": 16, "h": 24 }, "rotated": false, "trimmed": false,
      "spriteSourceSize": { "x": 0, "y": 0, "w": 16, "h": 24 }, "sourceSize": { "w": 16, "h": 24 }, "duration": 100 },
    { "filename": "hero 2.aseprite", "frame": { "x": 32, "y": 0, "w": 16, "h": 24 }, "rotated": false, "trimmed": false,
      "spriteSourceSize": { "x": 0, "y": 0, "w": 16, "h": 24 }, "sourceSize": { "w": 16, "h": 24 }, "duration": 50 },
    { "filename": "hero 3.aseprite", "frame": { "x": 48, "y": 0, "w": 16, "h": 24 }, "rotated": false, "trimmed": false,
      "spriteSourceSize": { "x": 0, "y": 0, "w": 16, "h": 24 }, "sourceSize": { "w": 16, "h": 24 }, "duration": 50 },
    { "filename": "hero 4.aseprite", "frame": { "x": 0, "y": 24, "w": 16, "h": 24 }, "rotated": false, "trimmed": false,
      "spriteSourceSize": { "x": 0, "y": 0, "w": 16, "h": 24 }, "sourceSize": { "w": 16, "h": 24 }, "duration": 80 }
  ],
  "meta": {
    "app": "https://www.aseprite.org/", "version": "1.3.7", "image": "hero.png", "format": "RGBA8888",
    "size": { "w": 64, "h": 48 }, "scale": "1",
    "frameTags": [
      { "name": "idle", "from": 0, "to": 1, "direction": "forward", "color": "#000000ff" },
      { "name": "run", "from": 1, "to": 4, "direction": "pingpong", "color": "#000000ff" },
      { "name": "hit", "from": 2, "to": 3, "direction": "reverse", "repeat": "1", "color": "#000000ff" }
    ],
    "layers": [], "slices": []
  }
})";

// TexturePacker JSON (hash) with trimmed frames and a custom pivot.
constexpr std::string_view kTexturePacker = R"({"frames": {
  "coin_01.png": { "frame": {"x":2,"y":2,"w":10,"h":12}, "rotated": false, "trimmed": true,
     "spriteSourceSize": {"x":3,"y":2,"w":10,"h":12}, "sourceSize": {"w":16,"h":16}, "pivot": {"x":0.5,"y":0.5} },
  "coin_02.png": { "frame": {"x":14,"y":2,"w":16,"h":16}, "rotated": false, "trimmed": false,
     "spriteSourceSize": {"x":0,"y":0,"w":16,"h":16}, "sourceSize": {"w":16,"h":16}, "pivot": {"x":0.5,"y":1.0} },
  "gem.png": { "frame": {"x":2,"y":20,"w":8,"h":8}, "rotated": false, "trimmed": false,
     "spriteSourceSize": {"x":0,"y":0,"w":8,"h":8}, "sourceSize": {"w":8,"h":8} }
 },
 "meta": { "app": "https://www.codeandweb.com/texturepacker", "image": "items.png", "size": {"w":32,"h":32}, "scale": "1" }})";

} // namespace

TEST_CASE("sprite atlas: packed .vsheet frames parse, map to uvs and round-trip") {
    const auto doc = parse(R"({"format":"gamut.spritesheet","version":2,"texture":null,"width":64,"height":32,
        "pixels_per_unit":16,
        "frames":[{"name":"a","x":0,"y":0,"w":16,"h":32},{"name":"b","x":16,"y":8,"w":32,"h":24,"pivot":[0.5,0]}],
        "clips":{"both":{"frames":["a","b",0],"fps":4},"range":{"from":"a","to":"b"}}})");
    auto s = parse_sprite_sheet(doc);
    REQUIRE(s.ok());
    // A pivot that is finite as a double but infinite as a float is rejected (ADR-1318).
    CHECK_FALSE(parse_sprite_sheet(parse(R"({"format":"gamut.spritesheet","version":2,"texture":null,"width":64,"height":32,
        "frames":[{"name":"a","x":0,"y":0,"w":16,"h":32,"pivot":[1e39,0]}]})")).ok());
    CHECK(s->packed());
    CHECK(s->frame_count() == 2);
    const math::Vec4 uv = s->frame_uv(1);
    CHECK(uv.x == doctest::Approx(0.25f));
    CHECK(uv.y == doctest::Approx(0.25f));
    CHECK(uv.z == doctest::Approx(0.75f));
    CHECK(uv.w == doctest::Approx(1.0f));
    CHECK(s->frame_uv(99).x == doctest::Approx(0.25f)); // clamped to the last frame
    REQUIRE(s->frame_size(1));
    CHECK(s->frame_size(1)->x == doctest::Approx(2.0f));
    CHECK(s->frame_size(1)->y == doctest::Approx(1.5f));
    CHECK_FALSE(s->frame_pivot(0));
    REQUIRE(s->frame_pivot(1));
    CHECK(s->frame_pivot(1)->y == doctest::Approx(0.0f));
    REQUIRE(s->find("both"));
    CHECK(s->find("both")->frames == std::vector<std::uint32_t>{0, 1, 0});
    CHECK(s->find("range")->frames == std::vector<std::uint32_t>{0, 1});

    // A frame applied to a Sprite sets uv, size and pivot.
    scene::SpriteComponent sp;
    apply_sprite_frame(*s, 1, sp);
    CHECK(sp.uv.x == doctest::Approx(0.25f));
    CHECK(sp.size.x == doctest::Approx(2.0f));
    CHECK(sp.pivot.y == doctest::Approx(0.0f));

    const json::Value out = to_json(*s);
    CHECK(out["version"].as_int() == 2);
    auto again = parse_sprite_sheet(out);
    REQUIRE(again.ok());
    CHECK(again->frames == s->frames);
    CHECK(again->width == 64);
    CHECK(again->pixels_per_unit == doctest::Approx(16));

    // Grid sheets are still written as version 1 (readable by older builds).
    SpriteSheet grid;
    grid.columns = 2;
    CHECK(to_json(grid)["version"].as_int() == 1);
    CHECK_FALSE(grid.frame_size(0));
}

TEST_CASE("sprite atlas: packed .vsheet errors name the problem") {
    const auto err = [](std::string_view text) {
        auto s = parse_sprite_sheet(parse(text));
        REQUIRE_FALSE(s.ok());
        return s.error().message;
    };
    CHECK(err(R"({"format":"gamut.spritesheet","version":1,"width":8,"height":8,"frames":[{"x":0,"y":0,"w":8,"h":8}]})").find("version 2") !=
          std::string::npos);
    CHECK(err(R"({"format":"gamut.spritesheet","version":2,"frames":[{"x":0,"y":0,"w":8,"h":8}]})").find("width") != std::string::npos);
    CHECK(err(R"({"format":"gamut.spritesheet","version":2,"width":8,"height":8,"frames":[{"x":4,"y":0,"w":8,"h":8}]})")
              .find("outside") != std::string::npos);
    CHECK(err(R"({"format":"gamut.spritesheet","version":2,"width":8,"height":8,"frames":[{"name":"a","x":0,"y":0,"w":4,"h":4},{"name":"a","x":4,"y":0,"w":4,"h":4}]})")
              .find("twice") != std::string::npos);
    CHECK(err(R"({"format":"gamut.spritesheet","version":2,"width":8,"height":8,"frames":[{"x":0,"y":0,"w":4,"h":4}],"clips":{"c":{"frames":["nope"]}}})")
              .find("frame name") != std::string::npos);
    CHECK(err(R"({"format":"gamut.spritesheet","version":4,"columns":1,"rows":1})").find("version") != std::string::npos);
}

TEST_CASE("sprite atlas: Aseprite JSON import keeps rects, tags, directions and durations") {
    const Uuid tex = Uuid::generate();
    AtlasImportReport rep;
    auto s = import_atlas_json(parse(kAseprite), tex, {}, &rep);
    REQUIRE(s.ok());
    CHECK(rep.source == "aseprite");
    CHECK(rep.image == "hero.png");
    CHECK(rep.trimmed == 0);
    CHECK(s->texture == tex);
    CHECK(s->width == 64);
    CHECK(s->height == 48);
    CHECK(s->pixels_per_unit == 0); // untrimmed: the Sprite keeps its size
    REQUIRE(s->frames.size() == 5);
    CHECK(s->frames[0].name == "hero 0");
    CHECK(s->frames[4].y == 24);
    CHECK_FALSE(s->frames[0].has_pivot);
    REQUIRE(s->clips.size() == 3);
    const SpriteClip* idle = s->find("idle");
    REQUIRE(idle);
    CHECK(idle->frames == std::vector<std::uint32_t>{0, 1});
    CHECK(idle->fps == doctest::Approx(10.0f)); // 100 ms frames
    CHECK(idle->loop);
    const SpriteClip* run = s->find("run");
    REQUIRE(run);
    CHECK(run->frames == std::vector<std::uint32_t>{1, 2, 3, 4, 3, 2}); // pingpong without repeated ends
    const SpriteClip* hit = s->find("hit");
    REQUIRE(hit);
    CHECK(hit->frames == std::vector<std::uint32_t>{3, 2});
    CHECK_FALSE(hit->loop); // repeat "1"
    CHECK(hit->fps == doctest::Approx(20.0f));
    // Mixed durations in "run" are reported, not silently dropped.
    bool warned = false;
    for (const auto& w : rep.warnings) warned |= w.find("'run'") != std::string::npos;
    CHECK(warned);
    // The result is a valid sheet that survives the .vsheet round trip.
    auto again = parse_sprite_sheet(to_json(*s));
    REQUIRE(again.ok());
    CHECK(again->find("run")->frames == run->frames);
}

TEST_CASE("sprite atlas: TexturePacker JSON import handles trimming, pivots and numbered clips") {
    AtlasImportReport rep;
    auto s = import_atlas_json(parse(kTexturePacker), Uuid{}, {}, &rep);
    REQUIRE(s.ok());
    CHECK(rep.source == "texturepacker");
    CHECK(rep.trimmed == 1);
    REQUIRE(s->frames.size() == 3);
    CHECK(s->frames[0].name == "coin_01");
    // Trimmed: the source centre (8, 8) sits at (5, 6) of the 10x12 trimmed frame.
    REQUIRE(s->frames[0].has_pivot);
    CHECK(s->frames[0].pivot.x == doctest::Approx(0.5f));
    CHECK(s->frames[0].pivot.y == doctest::Approx(0.5f));
    // A bottom pivot (y-down 1.0) becomes Sprite pivot y = 0.
    REQUIRE(s->frames[1].has_pivot);
    CHECK(s->frames[1].pivot.y == doctest::Approx(0.0f));
    CHECK_FALSE(s->frames[2].has_pivot);
    // Trimmed frames need per-frame sizes: pixels_per_unit defaults to the tallest source.
    CHECK(s->pixels_per_unit == doctest::Approx(16.0f));
    // No tags: numbered names group into a clip; the lone "gem" is not a clip.
    REQUIRE(s->clips.size() == 1);
    CHECK(s->clips[0].name == "coin");
    CHECK(s->clips[0].frames == std::vector<std::uint32_t>{0, 1});
    CHECK(s->clips[0].fps == doctest::Approx(10.0f)); // default_fps (no durations)

    AtlasImportOptions o;
    o.pixels_per_unit = 32;
    CHECK(import_atlas_json(parse(kTexturePacker), Uuid{}, o)->pixels_per_unit == doctest::Approx(32.0f));
}

TEST_CASE("sprite atlas: import rejects out-of-bounds and unknown documents") {
    const auto err = [](std::string_view text) {
        auto s = import_atlas_json(parse(text), Uuid{});
        REQUIRE_FALSE(s.ok());
        return s.error().message;
    };
    CHECK(err(R"({"frames":[]})").find("meta") != std::string::npos);
    // A rotated 2x6 frame covers 6x2 pixels: it fits an 8x4 image upright-swapped, not at x 4.
    CHECK(err(R"({"frames":{"a":{"frame":{"x":4,"y":0,"w":2,"h":6},"rotated":true}},"meta":{"size":{"w":8,"h":4}}})").find("rotated") !=
          std::string::npos);
    CHECK(err(R"({"frames":{"a":{"frame":{"x":6,"y":0,"w":4,"h":4}}},"meta":{"size":{"w":8,"h":8}}})").find("outside") != std::string::npos);
    CHECK(err(R"({"frames":{"a":{"frame":{"x":0,"y":0,"w":4,"h":4}}},"meta":{}})").find("meta.size") != std::string::npos);
    // A tag past the last frame is skipped with a warning, and a default clip remains.
    AtlasImportReport rep;
    auto s = import_atlas_json(parse(R"({"frames":[{"filename":"a","frame":{"x":0,"y":0,"w":4,"h":4},"duration":100}],
        "meta":{"app":"aseprite","size":{"w":8,"h":8},"frameTags":[{"name":"bad","from":0,"to":5}]}})"),
                               Uuid{}, {}, &rep);
    REQUIRE(s.ok());
    CHECK(rep.warnings.size() == 1);
    REQUIRE(s->clips.size() == 1);
    CHECK(s->clips[0].name == "default");
}

TEST_CASE("sprite atlas: skyline packing never overlaps and stays inside the atlas") {
    std::mt19937 rng(7);
    std::uniform_int_distribution<std::uint32_t> dim(1, 64);
    std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes;
    std::uint64_t area = 0;
    for (int i = 0; i < 300; ++i) {
        sizes.emplace_back(dim(rng), dim(rng));
        area += static_cast<std::uint64_t>(sizes.back().first) * sizes.back().second;
    }
    const std::uint32_t pad = 2;
    auto r = pack_rectangles(sizes, pad, 4096);
    REQUIRE(r.ok());
    CHECK((r->width & (r->width - 1)) == 0); // powers of two
    CHECK((r->height & (r->height - 1)) == 0);
    REQUIRE(r->positions.size() == sizes.size());
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        const auto [w, h] = sizes[i];
        const PackedRect p = r->positions[i];
        CHECK(p.x >= pad);
        CHECK(p.y >= pad);
        CHECK(p.x + w + pad <= r->width);
        CHECK(p.y + h + pad <= r->height);
        for (std::size_t j = i + 1; j < sizes.size(); ++j) {
            const PackedRect q = r->positions[j];
            // Padded boxes must not overlap, so frames are at least `pad` pixels apart.
            const bool apart = p.x + w + pad <= q.x || q.x + sizes[j].first + pad <= p.x || p.y + h + pad <= q.y ||
                               q.y + sizes[j].second + pad <= p.y;
            if (!apart) FAIL("rectangles " << i << " and " << j << " overlap");
        }
    }
    const double fill = static_cast<double>(area) / (static_cast<double>(r->width) * r->height);
    MESSAGE("300 random rects: " << r->width << "x" << r->height << " atlas, " << fill * 100 << "% filled");
    CHECK(fill > 0.5);

    // One rect: smallest power of two that holds it with padding.
    const std::pair<std::uint32_t, std::uint32_t> one[] = {{30, 10}};
    auto single = pack_rectangles(one, 1, 4096);
    REQUIRE(single.ok());
    CHECK(single->width == 32);
    CHECK(single->height == 16);
    // Too big, empty and zero-sized inputs fail with a reason.
    const std::pair<std::uint32_t, std::uint32_t> huge[] = {{5000, 10}};
    CHECK(pack_rectangles(huge, 2, 4096).error().code == ErrorCode::LimitExceeded);
    CHECK_FALSE(pack_rectangles({}, 2, 4096).ok());
    const std::pair<std::uint32_t, std::uint32_t> zero[] = {{0, 10}};
    CHECK_FALSE(pack_rectangles(zero, 2, 4096).ok());
    std::vector<std::pair<std::uint32_t, std::uint32_t>> many(100, {60, 60});
    CHECK(pack_rectangles(many, 2, 256).error().code == ErrorCode::LimitExceeded);
}

TEST_CASE("sprite atlas: the animator applies packed frame sizes and pivots") {
    const Uuid tex = Uuid::generate(), sheet_id = Uuid::generate();
    auto sheet = std::make_shared<SpriteSheet>(*import_atlas_json(parse(kTexturePacker), tex));
    AnimationSystem anim(AnimationSettings{.sheets = [&](const Uuid& id) -> std::shared_ptr<const SpriteSheet> {
        return id == sheet_id ? sheet : nullptr;
    }});
    scene::Scene s;
    const scene::Entity e = s.create("Coin");
    s.world().add<scene::SpriteComponent>(e);
    SpriteAnimatorComponent a;
    a.sheet = sheet_id;
    a.clip = "coin";
    s.world().add<SpriteAnimatorComponent>(e, a);
    anim.update_sprites(s, 0);
    const auto* sp = s.world().get<scene::SpriteComponent>(e);
    CHECK(sp->texture_asset == tex);
    CHECK(sp->size.x == doctest::Approx(10.0f / 16.0f)); // trimmed frame: 10x12 px at 16 px/unit
    CHECK(sp->size.y == doctest::Approx(12.0f / 16.0f));
    anim.update_sprites(s, 0.1f); // next frame: full 16x16 with a bottom pivot
    CHECK(sp->size.x == doctest::Approx(1.0f));
    CHECK(sp->pivot.y == doctest::Approx(0.0f));
}

TEST_CASE("sprite atlas: frame sources and pack settings round-trip for re-packing") {
    SpriteSheet s;
    s.width = 32;
    s.height = 16;
    s.frames = {SpriteFrame{.name = "a", .x = 0, .y = 0, .w = 8, .h = 8}, SpriteFrame{.name = "b", .x = 8, .y = 0, .w = 8, .h = 8}};
    CHECK_FALSE(s.repackable());
    s.pack = {.present = true, .padding = 3, .max_size = 512, .extrude = false, .fps = 12.0f};
    CHECK_FALSE(s.repackable()); // frames lack sources
    s.frames[0].source = Uuid::generate();
    s.frames[1].source = Uuid::generate();
    CHECK(s.repackable());
    auto back = parse_sprite_sheet(to_json(s));
    REQUIRE(back.ok());
    CHECK(back->pack == s.pack);
    CHECK(back->frames == s.frames);
    CHECK(back->repackable());
    // Malformed settings are rejected with the field named.
    auto doc = to_json(s);
    json::Value pk = json::Value::object();
    pk.set("max_size", 0);
    doc.set("pack", std::move(pk));
    auto bad = parse_sprite_sheet(doc);
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("pack.max_size") != std::string::npos);
    auto doc2 = to_json(s);
    json::Value frames = doc2["frames"];
    frames.as_array()[0].set("source", 5);
    doc2.set("frames", std::move(frames));
    auto bad2 = parse_sprite_sheet(doc2);
    REQUIRE_FALSE(bad2.ok());
    CHECK(bad2.error().message.find("'source'") != std::string::npos);
}

TEST_CASE("sprite atlas: rotated TexturePacker frames keep their upright size (ADR-1523)") {
    // TexturePacker with "Allow rotation": the 10x20 frame lies on its side (20x10 pixels from 0,0)
    // and is also trimmed from a 16x24 source, offset (3, 2).
    constexpr std::string_view kRotated = R"({
      "frames": {
        "tall.png": { "frame": {"x":0,"y":0,"w":10,"h":20}, "rotated": true, "trimmed": true,
                      "spriteSourceSize": {"x":3,"y":2,"w":10,"h":20}, "sourceSize": {"w":16,"h":24} },
        "flat.png": { "frame": {"x":0,"y":12,"w":8,"h":4}, "rotated": false, "trimmed": false,
                      "spriteSourceSize": {"x":0,"y":0,"w":8,"h":4}, "sourceSize": {"w":8,"h":4} }
      },
      "meta": { "app": "https://www.codeandweb.com/texturepacker", "size": {"w":32,"h":16} } })";
    auto s = import_atlas_json(parse(kRotated), Uuid{});
    REQUIRE(s.ok());
    REQUIRE(s->frames.size() == 2);
    const SpriteFrame& tall = s->frames[0];
    CHECK(tall.rotated);
    CHECK(tall.w == 10);
    CHECK(tall.h == 20);
    CHECK_FALSE(s->frames[1].rotated);
    CHECK(s->frame_rotated(0));
    CHECK_FALSE(s->frame_rotated(1));
    // The uv region is the 20x10 footprint in the 32x16 texture.
    const math::Vec4 uv = s->frame_uv(0);
    CHECK(uv.x == doctest::Approx(0.0f));
    CHECK(uv.y == doctest::Approx(0.0f));
    CHECK(uv.z == doctest::Approx(20.0f / 32.0f));
    CHECK(uv.w == doctest::Approx(10.0f / 16.0f));
    // Size and pivot are upright: the source centre (8, 12) sits at (5, 10) of the trimmed frame.
    REQUIRE(s->pixels_per_unit == doctest::Approx(24.0f));
    CHECK(s->frame_size(0)->x == doctest::Approx(10.0f / 24.0f));
    CHECK(s->frame_size(0)->y == doctest::Approx(20.0f / 24.0f));
    CHECK(s->frame_pivot(0)->x == doctest::Approx(0.5f));
    CHECK(s->frame_pivot(0)->y == doctest::Approx(0.5f));

    // apply_sprite_frame marks the Sprite's region rotated, and clears it for an upright frame.
    scene::SpriteComponent sprite;
    apply_sprite_frame(*s, 0, sprite);
    CHECK(sprite.uv_rotated);
    CHECK(sprite.uv.z == doctest::Approx(20.0f / 32.0f));
    apply_sprite_frame(*s, 1, sprite);
    CHECK_FALSE(sprite.uv_rotated);

    // Saved as version 3 with "rotated"; a sheet without rotated frames stays version 2.
    const json::Value doc = to_json(*s);
    CHECK(doc["version"].as_int(0) == 3);
    CHECK(doc["frames"][0]["rotated"].as_bool(false));
    CHECK(doc["frames"][1].find("rotated") == nullptr);
    auto back = parse_sprite_sheet(doc);
    REQUIRE(back.ok());
    CHECK(back->frames == s->frames);
    SpriteSheet upright = *s;
    upright.frames[0].rotated = false;
    upright.frames[0].w = 20;
    upright.frames[0].h = 10;
    CHECK(to_json(upright)["version"].as_int(0) == 2);
}

TEST_CASE("sprite sheet: rotated frames are validated by their footprint (ADR-1523)") {
    const auto sheet = [](std::int64_t version, std::string_view frame) {
        return parse(std::format(R"({{"format":"gamut.spritesheet","version":{},"width":8,"height":4,"frames":[{}]}})", version, frame));
    };
    CHECK(parse_sprite_sheet(sheet(3, R"({"x":0,"y":0,"w":4,"h":8,"rotated":true})")).ok());
    // Upright 4x8 does not fit a 4-pixel-high texture; the rotated footprint 8x4 does.
    CHECK_FALSE(parse_sprite_sheet(sheet(3, R"({"x":0,"y":0,"w":4,"h":8})")).ok());
    CHECK_FALSE(parse_sprite_sheet(sheet(3, R"({"x":1,"y":0,"w":4,"h":8,"rotated":true})")).ok());
    // "rotated" needs version 3 (older builds would draw the frame sideways) and must be a bool.
    CHECK_FALSE(parse_sprite_sheet(sheet(2, R"({"x":0,"y":0,"w":4,"h":8,"rotated":true})")).ok());
    CHECK_FALSE(parse_sprite_sheet(sheet(3, R"({"x":0,"y":0,"w":4,"h":8,"rotated":1})")).ok());
}

TEST_CASE("sprite atlas: Aseprite slices give pivots and named regions (ADR-1524)") {
    // Two 16x16 canvas frames side by side; frame 1 is trimmed to 12x14 from (2, 2). The "feet"
    // slice keys a pivot at (8, 15) on frame 0 and (6, 15) from frame 1; "gem" marks a 4x4 region.
    constexpr std::string_view kSliced = R"({
      "frames": [
        { "filename": "hero 0.aseprite", "frame": {"x":0,"y":0,"w":16,"h":16}, "rotated": false, "trimmed": false,
          "spriteSourceSize": {"x":0,"y":0,"w":16,"h":16}, "sourceSize": {"w":16,"h":16}, "duration": 100 },
        { "filename": "hero 1.aseprite", "frame": {"x":16,"y":0,"w":12,"h":14}, "rotated": false, "trimmed": true,
          "spriteSourceSize": {"x":2,"y":2,"w":12,"h":14}, "sourceSize": {"w":16,"h":16}, "duration": 100 }
      ],
      "meta": { "app": "https://www.aseprite.org/", "size": {"w":32,"h":16},
        "slices": [
          { "name": "feet", "color": "#0000ffff", "keys": [
              { "frame": 1, "bounds": {"x":4,"y":12,"w":4,"h":4}, "pivot": {"x":2,"y":3} },
              { "frame": 0, "bounds": {"x":6,"y":12,"w":4,"h":4}, "pivot": {"x":2,"y":3} } ] },
          { "name": "gem", "color": "#ff0000ff", "keys": [
              { "frame": 0, "bounds": {"x":2,"y":3,"w":4,"h":4}, "center": {"x":1,"y":1,"w":2,"h":2} } ] },
          { "name": "", "keys": [] },
          { "name": "late", "keys": [ { "frame": 9, "bounds": {"x":0,"y":0,"w":1,"h":1} } ] },
          { "name": "other_pivot", "keys": [ { "frame": 0, "bounds": {"x":0,"y":0,"w":2,"h":2}, "pivot": {"x":1,"y":1} } ] }
        ] } })";
    AtlasImportReport rep;
    auto s = import_atlas_json(parse(kSliced), Uuid{}, {}, &rep);
    REQUIRE(s.ok());
    CHECK(rep.slices == 3); // feet, gem, other_pivot (the nameless and out-of-range ones are skipped)
    CHECK(rep.slice_pivots == 2);
    CHECK(rep.slice_regions == 3);
    CHECK(std::count_if(rep.warnings.begin(), rep.warnings.end(), [](const std::string& w) { return w.find("skipped") != std::string::npos; }) == 2);
    CHECK(std::any_of(rep.warnings.begin(), rep.warnings.end(), [](const std::string& w) { return w.find("'other_pivot' also has a pivot") != std::string::npos; }));
    // Frame 0: canvas pivot (8, 15) of a 16x16 frame -> (0.5, 1/16) y up.
    REQUIRE(s->frame_pivot(0));
    CHECK(s->frame_pivot(0)->x == doctest::Approx(0.5f));
    CHECK(s->frame_pivot(0)->y == doctest::Approx(1.0f / 16.0f));
    // Frame 1 uses its own key: canvas (6, 15) minus the trim offset (2, 2) -> (4, 13) of 12x14.
    REQUIRE(s->frame_pivot(1));
    CHECK(s->frame_pivot(1)->x == doctest::Approx(4.0f / 12.0f));
    CHECK(s->frame_pivot(1)->y == doctest::Approx(1.0f - 13.0f / 14.0f));
    // Regions come after the animation frames, so the clip still has the two frames.
    REQUIRE(s->frames.size() == 5);
    REQUIRE(s->clips.size() == 1);
    CHECK(s->clips[0].frames == std::vector<std::uint32_t>{0, 1});
    const auto gem = s->find_frame("gem");
    REQUIRE(gem);
    const SpriteFrame& g = s->frames[*gem];
    CHECK(g.x == 2);
    CHECK(g.y == 3);
    CHECK(g.w == 4);
    CHECK(g.h == 4);
    CHECK_FALSE(g.has_pivot);
    // The feet region is keyed first on frame 0 (keys are sorted by frame) and keeps its pivot.
    const auto feet = s->find_frame("feet");
    REQUIRE(feet);
    CHECK(s->frames[*feet].x == 6);
    CHECK(s->frames[*feet].y == 12);
    CHECK(s->frames[*feet].pivot.x == doctest::Approx(0.5f));
    CHECK(s->frames[*feet].pivot.y == doctest::Approx(0.25f));
    // The sheet with its region frames round-trips.
    auto back = parse_sprite_sheet(to_json(*s));
    REQUIRE(back.ok());
    CHECK(back->frames == s->frames);
}

TEST_CASE("sprite atlas: slices cut to trimmed pixels or outside them are reported (ADR-1524)") {
    constexpr std::string_view kTrimmed = R"({
      "frames": { "a": { "frame": {"x":0,"y":0,"w":8,"h":8}, "rotated": false, "trimmed": true,
                         "spriteSourceSize": {"x":4,"y":4,"w":8,"h":8}, "sourceSize": {"w":16,"h":16} } },
      "meta": { "app": "https://www.aseprite.org/", "size": {"w":8,"h":8},
        "slices": [ { "name": "edge", "keys": [ { "frame": 0, "bounds": {"x":2,"y":2,"w":4,"h":4} } ] },
                    { "name": "gone", "keys": [ { "frame": 0, "bounds": {"x":0,"y":0,"w":3,"h":3} } ] } ] } })";
    AtlasImportReport rep;
    auto s = import_atlas_json(parse(kTrimmed), Uuid{}, {}, &rep);
    REQUIRE(s.ok());
    CHECK(rep.slice_regions == 1);
    const auto edge = s->find_frame("edge");
    REQUIRE(edge);
    CHECK(s->frames[*edge].x == 0);
    CHECK(s->frames[*edge].w == 2);
    CHECK_FALSE(s->find_frame("gone"));
    CHECK(std::any_of(rep.warnings.begin(), rep.warnings.end(), [](const std::string& w) { return w.find("cut to the trimmed") != std::string::npos; }));
    CHECK(std::any_of(rep.warnings.begin(), rep.warnings.end(), [](const std::string& w) { return w.find("covers no pixels") != std::string::npos; }));
}

TEST_CASE("sprite atlas: Aseprite split layers give one clip per layer and tag (ADR-1539)") {
    // Two layers (Body, Hat) of a three-frame sprite exported with Split Layers and Ignore Empty:
    // the hat has no image on frame 1. Tags count the sprite's frames, not the listed ones.
    std::string frames;
    const auto add = [&](const char* name, int x, int duration) {
        if (!frames.empty()) frames += ",";
        frames += std::format(R"({{ "filename": "{}", "frame": {{"x":{},"y":0,"w":8,"h":8}}, "rotated": false, "trimmed": false,
            "spriteSourceSize": {{"x":0,"y":0,"w":8,"h":8}}, "sourceSize": {{"w":8,"h":8}}, "duration": {} }})",
                              name, x, duration);
    };
    add("hero (Body) 0.aseprite", 0, 100);
    add("hero (Body) 1.aseprite", 8, 100);
    add("hero (Body) 2.aseprite", 16, 100);
    add("hero (Hat) 0.aseprite", 24, 100);
    add("hero (Hat) 2.aseprite", 32, 100);
    const std::string doc = std::format(R"({{ "frames": [{}], "meta": {{ "app": "https://www.aseprite.org/", "size": {{"w":40,"h":8}},
        "frameTags": [ {{ "name": "idle", "from": 0, "to": 0, "direction": "forward" }},
                       {{ "name": "walk", "from": 0, "to": 2, "direction": "pingpong" }} ],
        "layers": [ {{ "name": "Body", "opacity": 255, "blendMode": "normal" }}, {{ "name": "Hat", "opacity": 255, "blendMode": "normal" }} ] }} }})",
                                        frames);
    AtlasImportReport rep;
    auto s = import_atlas_json(parse(doc), Uuid{}, {}, &rep);
    REQUIRE(s.ok());
    CHECK(rep.layers == 2);
    REQUIRE(s->find("Body/idle"));
    CHECK(s->find("Body/idle")->frames == std::vector<std::uint32_t>{0});
    REQUIRE(s->find("Hat/idle"));
    CHECK(s->find("Hat/idle")->frames == std::vector<std::uint32_t>{3});
    REQUIRE(s->find("Body/walk"));
    CHECK(s->find("Body/walk")->frames == std::vector<std::uint32_t>{0, 1, 2, 1});
    REQUIRE(s->find("Hat/walk"));
    CHECK(s->find("Hat/walk")->frames == std::vector<std::uint32_t>{3, 4}); // frame 1 is empty
    CHECK_FALSE(s->find("walk"));
    CHECK(std::any_of(rep.warnings.begin(), rep.warnings.end(),
                      [](const std::string& w) { return w.find("layer 'Hat' has no image on 1 of the frames of 'walk'") != std::string::npos; }));

    // Without tags each layer is one looping clip named after it.
    const std::string untagged = std::format(R"({{ "frames": [{}], "meta": {{ "app": "https://www.aseprite.org/", "size": {{"w":40,"h":8}},
        "layers": [ {{ "name": "Body" }}, {{ "name": "Hat" }} ] }} }})",
                                             frames);
    auto u = import_atlas_json(parse(untagged), Uuid{}, {}, &rep);
    REQUIRE(u.ok());
    REQUIRE(u->clips.size() == 2);
    CHECK(u->find("Body")->frames == std::vector<std::uint32_t>{0, 1, 2});
    CHECK(u->find("Hat")->frames == std::vector<std::uint32_t>{3, 4});
    CHECK(u->find("Hat")->loop);

    // A merged sheet that only lists its layers is not split: tags work as before.
    AtlasImportReport merged_rep;
    auto merged = import_atlas_json(parse(R"({ "frames": [
        { "filename": "hero 0.aseprite", "frame": {"x":0,"y":0,"w":8,"h":8}, "duration": 100 },
        { "filename": "hero 1.aseprite", "frame": {"x":8,"y":0,"w":8,"h":8}, "duration": 100 } ],
      "meta": { "app": "https://www.aseprite.org/", "size": {"w":16,"h":8},
        "frameTags": [ { "name": "walk", "from": 0, "to": 1, "direction": "forward" } ],
        "layers": [ { "name": "Body" }, { "name": "Hat" } ] } })"),
                                    Uuid{}, {}, &merged_rep);
    REQUIRE(merged.ok());
    CHECK(merged_rep.layers == 0);
    REQUIRE(merged->find("walk"));
    CHECK(merged->find("walk")->frames == std::vector<std::uint32_t>{0, 1});
    CHECK(merged_rep.warnings.empty());
}
