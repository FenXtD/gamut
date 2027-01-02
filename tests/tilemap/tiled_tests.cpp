// SPDX-License-Identifier: Apache-2.0
// Tiled JSON map import (ADR-2689): encodings, flags, chunks, groups, tilesets and rejections.
#include "gamut/core/compress.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/json.hpp"
#include "gamut/tilemap/tiled.hpp"

#include <doctest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace gamut;
using namespace gamut::tilemap;

namespace {

// A 64x32 image of 16x16 tiles: 4 columns, 2 rows.
constexpr const char* kTileset = R"("firstgid":1,"name":"dungeon","image":"art/dungeon.png","imagewidth":64,"imageheight":32,)"
                                 R"("tilewidth":16,"tileheight":16,"columns":4,"tilecount":8,"margin":0,"spacing":0)";

// Gids of the 3x2 test layer, row by row from the top: tile 0; tile 1 flipped horizontally;
// empty; tile 2 turned clockwise (H + D); empty; tile 7.
const std::vector<std::uint32_t> kGids = {1, 0x80000002u, 0, 0xA0000003u, 0, 8};

json::Value parse(std::string_view text) {
    auto doc = json::parse(text);
    REQUIRE_MESSAGE(doc.ok(), text);
    return *doc;
}

std::string map_text(std::string_view layer_fields, std::string_view tileset = kTileset, std::string_view extra = "") {
    return std::format(R"({{"type":"map","orientation":"orthogonal","width":3,"height":2,"tilewidth":16,"tileheight":16,)"
                       R"("infinite":false,{}"tilesets":[{{{}}}],"layers":[{{"type":"tilelayer","name":"Ground","width":3,)"
                       R"("height":2,"x":0,"y":0,"opacity":1,"visible":true,{}}}]}})",
                       extra, tileset, layer_fields);
}

Result<TiledMap> import_text(std::string_view text, const TiledImportOptions& options = {}) {
    return import_tiled_map(parse(text), options);
}

void check_test_layer(const TiledMap& m, math::Vec2 offset_cells = {}) {
    REQUIRE(m.layers.size() == 1);
    REQUIRE(m.tilesets.size() == 1);
    const TilemapComponent& map = m.layers[0].map;
    CHECK(map.cells.size() == 4);
    const auto ox = static_cast<std::int32_t>(offset_cells.x), oy = static_cast<std::int32_t>(offset_cells.y);
    const Cell* a = map.cell(0 + ox, -1 + oy);
    const Cell* b = map.cell(1 + ox, -1 + oy);
    const Cell* c = map.cell(0 + ox, -2 + oy);
    const Cell* d = map.cell(2 + ox, -2 + oy);
    REQUIRE(a);
    REQUIRE(b);
    REQUIRE(c);
    REQUIRE(d);
    CHECK(*a == Cell{.tile = 0});
    CHECK(b->tile == 1);
    CHECK(b->flip_x);
    CHECK_FALSE(b->flip_y);
    CHECK(b->rotation == 0);
    CHECK(c->tile == 2);
    const TileOrientation turned{c->flip_x, c->flip_y, c->rotation};
    CHECK(turned == canonical(orientation_from_tiled(true, false, true)));
    CHECK(turned == TileOrientation{false, false, 3}); // a clockwise quarter turn
    CHECK(*d == Cell{.tile = 7});
    CHECK(map.cell(2 + ox, -1 + oy) == nullptr);
}

std::string base64_of(const std::vector<std::uint8_t>& bytes) { return base64_encode(bytes); }

std::vector<std::uint8_t> le_bytes(const std::vector<std::uint32_t>& gids) {
    std::vector<std::uint8_t> out;
    for (std::uint32_t g : gids)
        for (int s = 0; s < 32; s += 8) out.push_back(static_cast<std::uint8_t>(g >> s));
    return out;
}

bool mentions(const TiledMap& m, std::string_view text) {
    return std::any_of(m.warnings.begin(), m.warnings.end(), [&](const std::string& w) { return w.find(text) != std::string::npos; });
}

} // namespace

TEST_CASE("tiled: a CSV layer imports its tiles, flips and turns with Tiled's top-left origin") {
    auto m = import_text(map_text(R"("data":[1,2147483650,0,2684354563,0,8])"));
    REQUIRE_MESSAGE(m.ok(), m.error().message);
    CHECK(m->width == 3);
    CHECK(m->height == 2);
    CHECK(m->tile_width == 16);
    CHECK_FALSE(m->infinite);
    check_test_layer(*m);
    CHECK(m->layers[0].name == "Ground");
    CHECK(m->layers[0].tileset == 0);
    const TilemapComponent& map = m->layers[0].map;
    CHECK(map.cell_size == math::Vec2{1, 1}); // one unit per tile by default
    CHECK(map.layer == 0);
    CHECK(map.visible);
    CHECK(map.revision == 0);
    const TiledTileset& ts = m->tilesets[0];
    CHECK(ts.name == "dungeon");
    CHECK(ts.image == "art/dungeon.png");
    CHECK(ts.source.empty());
    CHECK(ts.first_gid == 1);
    CHECK(ts.tileset.columns == 4);
    CHECK(ts.tileset.rows == 2);
    CHECK(ts.tileset.texture == Uuid{});
    CHECK(m->warnings.empty());

    TiledImportOptions o;
    o.pixels_per_unit = 32;
    auto half = import_text(map_text(R"("data":[1,2147483650,0,2684354563,0,8])"), o);
    REQUIRE(half.ok());
    CHECK(half->layers[0].map.cell_size == math::Vec2{0.5f, 0.5f});
}

TEST_CASE("tiled: base64 layers decode uncompressed, zlib, gzip and zstd data") {
    const std::string plain = base64_of(le_bytes(kGids));
    CHECK(plain == "AQAAAAIAAIAAAAAAAwAAoAAAAAAIAAAA");
    // zlib and gzip payloads as Python's zlib.compress and gzip.compress(mtime=0) write them.
    const std::string zlib = "eJxjZGBgYGJgaABSDMwMDAtANAcQAwAOvAEv";
    const std::string gzip = "H4sIAAAAAAAC/2NkYGBgYmBoAFIMzAwMC0A0BxADAJBqKAQYAAAA";
    const std::string zstd = base64_of(zstd_compress(std::span<const std::uint8_t>(le_bytes(kGids))));
    for (const auto& [compression, data] : std::vector<std::pair<std::string, std::string>>{
             {"", plain}, {"zlib", zlib}, {"gzip", gzip}, {"zstd", zstd}}) {
        CAPTURE(compression);
        auto m = import_text(map_text(std::format(R"("encoding":"base64","compression":"{}","data":"{}")", compression, data)));
        REQUIRE_MESSAGE(m.ok(), m.error().message);
        check_test_layer(*m);
    }

    // Wrong sizes, corrupt streams and unknown schemes are errors, not partial maps.
    const std::string five = "eJxjZGBgYGJgaABSDMwMDAtANAAKAAEn"; // zlib of five gids, one short
    auto short_zlib = import_text(map_text(std::format(R"("encoding":"base64","compression":"zlib","data":"{}")", five)));
    REQUIRE_FALSE(short_zlib.ok());
    CHECK(short_zlib.error().message.find("layer \"Ground\"") != std::string::npos);
    std::string bad_crc = gzip;
    bad_crc[bad_crc.size() - 10] = bad_crc[bad_crc.size() - 10] == 'A' ? 'B' : 'A';
    CHECK_FALSE(import_text(map_text(std::format(R"("encoding":"base64","compression":"gzip","data":"{}")", bad_crc))).ok());
    CHECK_FALSE(import_text(map_text(R"("encoding":"base64","compression":"gzip","data":"AAAA")")).ok());
    CHECK_FALSE(import_text(map_text(R"("encoding":"base64","compression":"zstd","data":"AAAAAAAA")")).ok());
    CHECK_FALSE(import_text(map_text(R"("encoding":"base64","compression":"lz4","data":"AAAA")")).ok());
    CHECK_FALSE(import_text(map_text(R"("encoding":"base64","data":"AQAAAA")")).ok());
    CHECK_FALSE(import_text(map_text(R"("encoding":"base64","data":"***")")).ok());
    CHECK_FALSE(import_text(map_text(R"("encoding":"hex","data":"00")")).ok());
    CHECK_FALSE(import_text(map_text(R"("data":[1,2,3])")).ok());
    CHECK_FALSE(import_text(map_text(R"("data":[1,2,3,4,5,-6])")).ok());
    CHECK_FALSE(import_text(map_text(R"("data":[1,2,3,4,5,4294967296])")).ok());
    CHECK_FALSE(import_text(map_text(R"("data":[1,2,3,4,5,1.5])")).ok());
}

TEST_CASE("tiled: infinite maps read chunks, and group layers pass on names, visibility, tint and offsets") {
    const std::string chunks =
        R"({"type":"map","orientation":"orthogonal","tilewidth":16,"tileheight":16,"infinite":true,"width":0,"height":0,)"
        R"("tilesets":[{)" + std::string(kTileset) + R"(}],"layers":[)"
        R"({"type":"tilelayer","name":"Far","chunks":[{"x":-16,"y":-16,"width":2,"height":1,"data":[1,0]},)"
        R"({"x":16,"y":0,"width":1,"height":2,"data":[0,5]}]},)"
        R"({"type":"group","name":"Level","opacity":0.5,"visible":false,"tintcolor":"#ff8000","offsetx":32,"offsety":-16,)"
        R"("layers":[{"type":"group","name":"Props","layers":[{"type":"tilelayer","name":"Crates","width":1,"height":1,)"
        R"("opacity":0.5,"tintcolor":"#80ffffff","data":[2]}]}]},)"
        R"({"type":"objectgroup","name":"Spawns","objects":[]},{"type":"imagelayer","name":"Sky","image":"sky.png"}]})";
    auto m = import_text(chunks);
    REQUIRE_MESSAGE(m.ok(), m.error().message);
    CHECK(m->infinite);
    REQUIRE(m->layers.size() == 2);
    const TilemapComponent& far = m->layers[0].map;
    CHECK(m->layers[0].name == "Far");
    CHECK(far.cells.size() == 2);
    CHECK(far.tile(-16, 15) == 0); // chunk row -16 is cell y 15
    CHECK(far.tile(16, -2) == 4);
    CHECK(far.layer == 0);

    const TiledLayer& crates = m->layers[1];
    CHECK(crates.name == "Level/Props/Crates");
    CHECK(crates.map.layer == 1);
    CHECK_FALSE(crates.map.visible); // the group is hidden
    CHECK(crates.map.tile(2, 0) == 1); // +2 tiles right, one tile up
    CHECK(crates.map.tint.r == doctest::Approx(1.0));
    CHECK(crates.map.tint.g == doctest::Approx(128.0 / 255.0));
    CHECK(crates.map.tint.b == doctest::Approx(0.0));
    CHECK(crates.map.tint.a == doctest::Approx(0.5 * 0.5 * 128.0 / 255.0));
    CHECK(mentions(*m, "object layer \"Spawns\" was skipped"));
    CHECK(mentions(*m, "image layer \"Sky\" was skipped"));
}

TEST_CASE("tiled: tilesets carry collision properties; unusable tilesets and stray ids are reported") {
    const std::string props =
        R"("firstgid":1,"name":"walls","image":"walls.png","imagewidth":32,"imageheight":32,"tilewidth":16,"tileheight":16,)"
        R"("columns":2,"tilecount":4,"properties":[{"name":"collision","type":"string","value":"solid"}],)"
        R"("tiles":[{"id":1,"properties":[{"name":"collision","type":"string","value":"one_way"}]},)"
        R"({"id":2,"properties":[{"name":"collision","type":"string","value":"none"}]},)"
        R"({"id":3,"animation":[{"tileid":0,"duration":100},{"tileid":2,"duration":250}],"objectgroup":{"objects":[]}},)"
        R"({"id":0,"animation":[{"tileid":9,"duration":100}]}])";
    auto m = import_text(map_text(R"("data":[1,2,3,4,0,0])", props));
    REQUIRE_MESSAGE(m.ok(), m.error().message);
    const Tileset& t = m->tilesets[0].tileset;
    CHECK(t.collision_of(0) == TileCollision::Solid);
    CHECK(t.collision_of(1) == TileCollision::OneWay);
    CHECK(t.collision_of(2) == TileCollision::None);
    CHECK(t.collision_of(3) == TileCollision::Solid);
    // Tile animations come across in seconds (ADR-2704); one naming a tile past the tileset is
    // dropped with a warning rather than failing the import.
    REQUIRE(t.animations.contains(3));
    CHECK(t.animations.at(3) == std::vector<TileFrame>{{0, 0.1f}, {2, 0.25f}});
    CHECK(t.animated_tile(3, 0.05) == 0);
    CHECK(t.animated_tile(3, 0.2) == 2);
    CHECK_FALSE(t.animations.contains(0));
    CHECK(mentions(*m, "tile 0: its animation has a frame without a valid tile or duration"));
    CHECK(mentions(*m, "collision shapes drawn in Tiled are ignored"));

    // A second tileset used by the same layer splits it; tilesets no layer uses are dropped.
    const std::string two = std::string(kTileset) + R"(},{"firstgid":9,"name":"walls","image":"walls.png","imagewidth":32,)"
                                                    R"("imageheight":32,"tilewidth":32,"tileheight":32,"columns":1,"tilecount":1},)"
                                                    R"({"firstgid":20,"name":"unused","image":"u.png","imagewidth":16,)"
                                                    R"("imageheight":16,"tilewidth":16,"tileheight":16,"columns":1,"tilecount":1)";
    auto split = import_text(map_text(R"("data":[1,9,0,0,0,10])", two));
    REQUIRE_MESSAGE(split.ok(), split.error().message);
    REQUIRE(split->layers.size() == 2);
    REQUIRE(split->tilesets.size() == 2);
    CHECK(split->layers[0].name == "Ground (dungeon)");
    CHECK(split->layers[1].name == "Ground (walls)");
    CHECK(split->layers[0].map.layer == split->layers[1].map.layer);
    CHECK(split->tilesets[split->layers[1].tileset].name == "walls");
    CHECK(split->layers[1].map.tile(1, -1) == 0);
    CHECK(mentions(*split, "tile ids that no tileset defines were skipped")); // gid 10 is past walls' one tile
    CHECK(mentions(*split, "32x32 tiles are stretched"));

    // Collections of images, margins and images that are not a whole grid cannot be placed.
    const std::string collection = R"("firstgid":1,"name":"props","tilewidth":16,"tileheight":16,"columns":0,"tilecount":1,)"
                                   R"("tiles":[{"id":0,"image":"crate.png"}])";
    auto skipped = import_text(map_text(R"("data":[1,0,0,0,0,0])", collection));
    REQUIRE(skipped.ok());
    CHECK(skipped->layers.empty());
    CHECK(skipped->tilesets.empty());
    CHECK(mentions(*skipped, "collection of images"));
    std::string margin(kTileset);
    margin.replace(margin.find("\"margin\":0"), 10, "\"margin\":1");
    auto margined = import_text(map_text(R"("data":[1,0,0,0,0,0])", margin));
    REQUIRE(margined.ok());
    CHECK(mentions(*margined, "margin or spacing"));
    std::string ragged(kTileset);
    ragged.replace(ragged.find("\"imagewidth\":64"), 15, "\"imagewidth\":70");
    auto cropped = import_text(map_text(R"("data":[1,0,0,0,0,0])", ragged));
    REQUIRE(cropped.ok());
    CHECK(mentions(*cropped, "not a whole grid"));
}

TEST_CASE("tiled: external tilesets load relative to the map, and maps Gamut cannot draw are refused") {
    const auto dir = std::filesystem::temp_directory_path() / std::format("gamut_tiled_{}", std::random_device{}());
    std::filesystem::create_directories(dir / "tilesets");
    const std::string tsj = R"({"type":"tileset","name":"dungeon","image":"../art/dungeon.png","imagewidth":64,"imageheight":32,)"
                            R"("tilewidth":16,"tileheight":16,"columns":4,"tilecount":8})";
    REQUIRE(fs::write_text_atomic(dir / "tilesets" / "dungeon.tsj", tsj).ok());
    REQUIRE(fs::write_text_atomic(dir / "level.tmj",
                             map_text(R"("data":[1,2147483650,0,2684354563,0,8])", R"("firstgid":1,"source":"tilesets/dungeon.tsj")"))
                .ok());
    auto m = load_tiled_map_file(dir / "level.tmj");
    REQUIRE_MESSAGE(m.ok(), m.error().message);
    check_test_layer(*m);
    CHECK(m->tilesets[0].source == "tilesets/dungeon.tsj");
    CHECK(m->tilesets[0].image == "art/dungeon.png");

    REQUIRE(fs::write_text_atomic(dir / "missing.tmj", map_text(R"("data":[1,0,0,0,0,0])", R"("firstgid":1,"source":"nope.tsj")")).ok());
    auto missing = load_tiled_map_file(dir / "missing.tmj");
    REQUIRE_FALSE(missing.ok());
    CHECK(missing.error().message.find("nope.tsj") != std::string::npos);
    std::filesystem::remove_all(dir);

    // Without a loader, external tilesets are an error rather than an empty map.
    CHECK_FALSE(import_text(map_text(R"("data":[1,0,0,0,0,0])", R"("firstgid":1,"source":"a.tsj")")).ok());
    // Isometric, hexagonal and staggered maps, tilesets without a firstgid and unknown layers.
    std::string iso = map_text(R"("data":[1,0,0,0,0,0])");
    iso.replace(iso.find("orthogonal"), 10, "isometric");
    auto refused = import_text(iso);
    REQUIRE_FALSE(refused.ok());
    CHECK(refused.error().message.find("isometric maps are not supported") != std::string::npos);
    CHECK_FALSE(import_text(R"({"type":"tileset"})").ok());
    CHECK_FALSE(import_text("[]").ok());
    CHECK_FALSE(import_text(map_text(R"("data":[1,0,0,0,0,0])", R"("name":"x")")).ok());
    std::string dup = std::string(kTileset) + "},{" + kTileset;
    CHECK_FALSE(import_text(map_text(R"("data":[1,0,0,0,0,0])", dup)).ok());
    std::string unknown = map_text(R"("data":[1,0,0,0,0,0])");
    unknown.replace(unknown.find("tilelayer"), 9, "voxels");
    CHECK_FALSE(import_text(unknown).ok());

    // Size limits hold before decoding: a huge declared layer fails without allocating it.
    TiledImportOptions small;
    small.max_cells = 5;
    CHECK_FALSE(import_text(map_text(R"("data":[1,0,0,0,0,0])"), small).ok());
    const std::string huge = R"({"type":"map","orientation":"orthogonal","tilewidth":16,"tileheight":16,"tilesets":[],"layers":[)"
                             R"({"type":"tilelayer","name":"Huge","width":1048576,"height":1048576,"data":[]}]})";
    auto refused_huge = import_text(huge);
    REQUIRE_FALSE(refused_huge.ok());
    CHECK(refused_huge.error().message.find("more than") != std::string::npos);
}
