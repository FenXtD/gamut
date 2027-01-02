// SPDX-License-Identifier: Apache-2.0
// Tiled maps into a project (ADR-2694): tile sets next to their images, a prefab per map, and
// re-imports that keep UUIDs and Studio-painted terrains.
#include "gamut/assets/database.hpp"
#include "gamut/assets/tiled_import.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/scene/prefab.hpp"
#include "gamut/tilemap/tilemap.hpp"

#include <doctest.h>

#include <filesystem>
#include <format>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace gamut;
namespace stdfs = std::filesystem;

namespace {

struct Project {
    stdfs::path root = stdfs::temp_directory_path() / std::format("gamut_tiled_project_{}", std::random_device{}());
    std::unique_ptr<assets::AssetDatabase> db;

    Project() {
        stdfs::create_directories(root / "assets" / "art");
        stdfs::create_directories(root / "assets" / "levels");
        stdfs::copy_file(stdfs::path(GAMUT_SOURCE_DIR) / "tests/fixtures/fuzz_seeds/dungeon_tiles.png",
                         root / "assets" / "art" / "dungeon.png");
        auto opened = assets::AssetDatabase::open(root);
        REQUIRE_MESSAGE(opened.ok(), opened.error().message);
        db = std::move(*opened);
    }
    ~Project() {
        db.reset();
        std::error_code ec;
        stdfs::remove_all(root, ec);
    }
    Project(const Project&) = delete;
    Project& operator=(const Project&) = delete;

    void write_map(std::string_view relative, std::string_view layers, std::string_view image = "../art/dungeon.png") const {
        const std::string text = std::format(
            R"({{"type":"map","orientation":"orthogonal","width":2,"height":2,"tilewidth":16,"tileheight":16,)"
            R"("tilesets":[{{"firstgid":1,"name":"dungeon","image":"{}","imagewidth":64,"imageheight":112,"tilewidth":16,)"
            R"("tileheight":16,"columns":4,"tilecount":28,"tiles":[{{"id":0,"properties":[{{"name":"collision",)"
            R"("type":"string","value":"solid"}}]}}]}}],"layers":[{}]}})",
            image, layers);
        REQUIRE(fs::write_text_atomic(root / "assets" / relative, text).ok());
    }
};

constexpr const char* kTwoLayers =
    R"({"type":"tilelayer","name":"Ground","width":2,"height":2,"data":[1,1,2,2147483651]},)"
    R"({"type":"tilelayer","name":"Decor","width":2,"height":2,"opacity":0.5,"data":[0,5,0,0]})";

json::Value read_json(const stdfs::path& p) {
    auto text = fs::read_text(p);
    REQUIRE(text.ok());
    auto doc = json::parse(*text);
    REQUIRE(doc.ok());
    return *doc;
}

// Prefab entities by name: uuid and Tilemap component JSON.
const json::Value* entity(const json::Value& prefab, std::string_view name) {
    for (const auto& e : prefab["entities"].as_array())
        if (e["name"].as_string_or("") == name) return &e;
    return nullptr;
}

} // namespace

TEST_CASE("tiled project import: tile sets next to their images and a prefab with one Tilemap per layer") {
    Project p;
    p.write_map("levels/cave.tmj", kTwoLayers);
    auto r = assets::import_tiled_project_map(*p.db, "assets/levels/cave.tmj");
    REQUIRE_MESSAGE(r.ok(), r.error().message);
    CHECK(r->prefab_path == "levels/cave.vprefab");
    REQUIRE(r->tilesets == std::vector<std::string>{"art/dungeon.vtileset"});
    CHECK(r->layers == 2);
    CHECK(r->cells == 5);
    CHECK(r->warnings.empty());

    const assets::AssetRecord* tex = p.db->find_path("art/dungeon.png");
    const assets::AssetRecord* ts = p.db->find_path("art/dungeon.vtileset");
    const assets::AssetRecord* prefab = p.db->find_path("levels/cave.vprefab");
    REQUIRE(tex);
    REQUIRE(ts);
    REQUIRE(prefab);
    CHECK(ts->kind == assets::AssetKind::Tileset);
    CHECK(prefab->kind == assets::AssetKind::Prefab);
    CHECK(prefab->uuid == r->prefab);
    auto tileset = tilemap::load_tileset_file(p.root / "assets/art/dungeon.vtileset");
    REQUIRE(tileset.ok());
    CHECK(tileset->texture == tex->uuid);
    CHECK(tileset->columns == 4);
    CHECK(tileset->rows == 7);
    CHECK(tileset->collision_of(0) == tilemap::TileCollision::Solid);
    CHECK(tileset->collision_of(1) == tilemap::TileCollision::None);

    // The prefab loads, and instantiates into Tilemaps that use the tile set, bottom layer first.
    tilemap::register_components();
    auto loaded = scene::load_prefab_file(p.root / "assets/levels/cave.vprefab");
    REQUIRE_MESSAGE(loaded.ok(), loaded.error().message);
    CHECK(loaded->name == "cave");
    CHECK(loaded->size() == 3);
    scene::Scene s;
    auto made = scene::instantiate(s, *loaded, r->prefab);
    REQUIRE_MESSAGE(made.ok(), made.error().message);
    const scene::Entity root = *made;
    const scene::Entity ground = s.find_by_name("Ground"), decor = s.find_by_name("Decor");
    REQUIRE(ground != scene::kNullEntity);
    REQUIRE(decor != scene::kNullEntity);
    CHECK(s.parent(ground) == root);
    const auto* g = s.world().get<tilemap::TilemapComponent>(ground);
    const auto* d = s.world().get<tilemap::TilemapComponent>(decor);
    REQUIRE(g);
    REQUIRE(d);
    CHECK(g->tileset == ts->uuid);
    CHECK(g->cells.size() == 4);
    CHECK(g->tile(0, -1) == 0);
    CHECK(g->cell(1, -2)->tile == 2);
    CHECK(g->cell(1, -2)->flip_x);
    CHECK(g->layer < d->layer);
    CHECK(d->tint.a == doctest::Approx(0.5));
    CHECK(d->tile(1, -1) == 4);
}

TEST_CASE("tiled project import: re-importing keeps UUIDs and terrains, and refuses files outside the project") {
    Project p;
    p.write_map("levels/cave.tmj", kTwoLayers);
    auto first = assets::import_tiled_project_map(*p.db, "levels/cave.tmj");
    REQUIRE_MESSAGE(first.ok(), first.error().message);
    const Uuid tileset_uuid = p.db->find_path("art/dungeon.vtileset")->uuid;
    const json::Value before = read_json(p.root / "assets/levels/cave.vprefab");

    // Studio painted terrains onto the tile set; one of them uses a tile a smaller grid drops.
    auto ts = tilemap::load_tileset_file(p.root / "assets/art/dungeon.vtileset");
    REQUIRE(ts.ok());
    tilemap::Terrain kept{.name = "grass"}, lost{.name = "lava"};
    kept.tiles.fill(3);
    lost.tiles.fill(27);
    ts->terrains = {kept, lost};
    REQUIRE(tilemap::save_tileset_file(p.root / "assets/art/dungeon.vtileset", *ts).ok());

    // The artist cropped the image to four rows in Tiled and re-exported.
    std::string smaller = kTwoLayers;
    p.write_map("levels/cave.tmj", smaller);
    {
        auto text = fs::read_text(p.root / "assets/levels/cave.tmj");
        REQUIRE(text.ok());
        std::string t = *text;
        t.replace(t.find("\"imageheight\":112"), 17, "\"imageheight\":64");
        t.replace(t.find("\"tilecount\":28"), 14, "\"tilecount\":16");
        REQUIRE(fs::write_text_atomic(p.root / "assets/levels/cave.tmj", t).ok());
    }
    auto again = assets::import_tiled_project_map(*p.db, "levels/cave.tmj");
    REQUIRE_MESSAGE(again.ok(), again.error().message);
    CHECK(again->prefab == first->prefab);
    CHECK(p.db->find_path("art/dungeon.vtileset")->uuid == tileset_uuid);
    auto updated = tilemap::load_tileset_file(p.root / "assets/art/dungeon.vtileset");
    REQUIRE(updated.ok());
    CHECK(updated->rows == 4);
    REQUIRE(updated->terrains.size() == 1);
    CHECK(updated->terrains[0].name == "grass");
    REQUIRE(again->warnings.size() == 1);
    CHECK(again->warnings[0].find("terrain \"lava\"") != std::string::npos);
    const json::Value after = read_json(p.root / "assets/levels/cave.vprefab");
    for (std::string_view name : {"cave", "Ground", "Decor"}) {
        CAPTURE(name);
        REQUIRE(entity(before, name));
        REQUIRE(entity(after, name));
        CHECK((*entity(before, name))["uuid"].as_string() == (*entity(after, name))["uuid"].as_string());
    }

    // Repeated layer names still get distinct entities; a custom prefab path is honoured.
    p.write_map("levels/twins.tmj", R"({"type":"tilelayer","name":"Tiles","width":2,"height":2,"data":[1,0,0,0]},)"
                                    R"({"type":"tilelayer","name":"Tiles","width":2,"height":2,"data":[0,2,0,0]})");
    assets::TiledProjectOptions o;
    o.prefab = "assets/prefabs/twins.vprefab";
    stdfs::create_directories(p.root / "assets/prefabs");
    auto twins = assets::import_tiled_project_map(*p.db, "levels/twins.tmj", o);
    REQUIRE_MESSAGE(twins.ok(), twins.error().message);
    CHECK(twins->prefab_path == "prefabs/twins.vprefab");
    const json::Value twin_doc = read_json(p.root / "assets/prefabs/twins.vprefab");
    REQUIRE(twin_doc["entities"].size() == 3);
    CHECK(twin_doc["entities"][1]["uuid"].as_string() != twin_doc["entities"][2]["uuid"].as_string());

    // Maps outside assets/, images that are not project textures, and bad prefab paths fail.
    CHECK_FALSE(assets::import_tiled_project_map(*p.db, "../cave.tmj").ok());
    CHECK_FALSE(assets::import_tiled_project_map(*p.db, "levels/missing.tmj").ok());
    p.write_map("levels/stray.tmj", kTwoLayers, "../../outside.png");
    auto stray = assets::import_tiled_project_map(*p.db, "levels/stray.tmj");
    REQUIRE_FALSE(stray.ok());
    CHECK(stray.error().message.find("is not a texture in the project's assets folder") != std::string::npos);
    o.prefab = "levels/cave.txt";
    CHECK_FALSE(assets::import_tiled_project_map(*p.db, "levels/cave.tmj", o).ok());
}
