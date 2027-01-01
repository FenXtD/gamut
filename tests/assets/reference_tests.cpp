// SPDX-License-Identifier: Apache-2.0
// Asset references (ADR-0175): UUID and path references, rename/move with path rewrites,
// delete, unreferenced assets and refusal cases.
#include "gamut/assets/references.hpp"
#include "gamut/core/fs.hpp"

#include "doctest.h"

#include <algorithm>
#include <filesystem>
#include <ostream>

using namespace gamut;
namespace sfs = std::filesystem;

namespace {

struct Proj {
    fs::Path root;
    Proj() {
        root = sfs::temp_directory_path() / ("gamut_refs_" + Uuid::generate().to_string().substr(0, 8));
        sfs::create_directories(root / "assets" / "audio");
        sfs::create_directories(root / "assets" / "textures");
        sfs::create_directories(root / "assets" / "models");
        sfs::create_directories(root / "scenes");
    }
    ~Proj() {
        std::error_code ec;
        sfs::remove_all(root, ec);
    }
    Proj(const Proj&) = delete;
    Proj& operator=(const Proj&) = delete;
    void write(const std::string& rel, const std::string& text) const { REQUIRE(fs::write_text_atomic(root / rel, text).ok()); }
    std::string read(const std::string& rel) const { return fs::read_text(root / rel).value_or(""); }
};

} // namespace

TEST_CASE("asset references: users by UUID and by path, dependencies, unreferenced, rename and delete") {
    Proj p;
    p.write("assets/textures/brick.png", "\x89PNG not really");
    p.write("assets/audio/hit.wav", "RIFF");
    p.write("assets/audio/unused.wav", "RIFF");
    p.write("assets/models/door.gltf", "{}");
    auto db = assets::AssetDatabase::open(p.root);
    REQUIRE(db.ok());
    auto& d = **db;
    const Uuid brick = d.find_path("textures/brick.png")->uuid;
    const Uuid hit = d.find_path("audio/hit.wav")->uuid;
    const Uuid unused = d.find_path("audio/unused.wav")->uuid;
    const Uuid door = d.find_path("models/door.gltf")->uuid;

    // A material names the texture by UUID, a scene names the material by UUID and the sound by
    // path, a script names the sound by path with single quotes.
    p.write("assets/materials/wall.vmat", "{\"gamut_material\":1,\"base_color_texture\":\"" + brick.to_string() + "\"}");
    REQUIRE(d.refresh().errors.empty());
    const Uuid wall = d.find_path("materials/wall.vmat")->uuid;
    p.write("scenes/main.vscene", "{\"entities\":[{\"uuid\":\"" + Uuid::generate().to_string() + "\",\"material\":\"" + wall.to_string() +
                                      "\",\"sound\":\"audio/hit.wav\",\"model\":\"" + door.to_string() + "\"}]}");
    p.write("assets/scripts/player.luau", "local s = 'audio/hit.wav'\nlocal t = \"assets/audio/hit.wav\"\n");
    REQUIRE(d.refresh().errors.empty());
    const auto idx = assets::ReferenceIndex::build(d);
    CHECK(idx.files_scanned() >= 3);

    const auto brick_users = idx.users(brick);
    REQUIRE(brick_users.size() == 1);
    CHECK(brick_users[0].file == "assets/materials/wall.vmat");
    CHECK_FALSE(brick_users[0].by_path);

    const auto hit_users = idx.users(hit);
    REQUIRE(hit_users.size() == 2);
    CHECK(hit_users[0].file == "assets/scripts/player.luau");
    CHECK(hit_users[0].by_path);
    CHECK(hit_users[0].count == 2);
    CHECK(hit_users[1].file == "scenes/main.vscene");

    CHECK(idx.dependencies("scenes/main.vscene").size() == 3); // material, door, sound; entity UUID ignored
    CHECK(idx.users(wall).size() == 1);

    const auto orphans = idx.unreferenced(d);
    CHECK(std::find(orphans.begin(), orphans.end(), unused) != orphans.end());
    CHECK(std::find(orphans.begin(), orphans.end(), brick) == orphans.end());

    // Rename the sound into another folder: UUID kept, both path references rewritten.
    auto rr = assets::rename_asset(d, hit, "audio/sfx/impact.wav");
    REQUIRE_MESSAGE(rr.ok(), rr.error().message);
    CHECK(rr->rewritten.size() == 2);
    CHECK(sfs::exists(p.root / "assets/audio/sfx/impact.wav"));
    CHECK(sfs::exists(p.root / "assets/audio/sfx/impact.wav.meta"));
    CHECK_FALSE(sfs::exists(p.root / "assets/audio/hit.wav"));
    REQUIRE(d.find(hit));
    CHECK(d.find(hit)->path == "audio/sfx/impact.wav");
    CHECK(p.read("scenes/main.vscene").find("\"audio/sfx/impact.wav\"") != std::string::npos);
    CHECK(p.read("assets/scripts/player.luau") == "local s = 'audio/sfx/impact.wav'\nlocal t = \"assets/audio/sfx/impact.wav\"\n");
    CHECK(assets::ReferenceIndex::build(d).users(hit).size() == 2);

    // UUID references survive a texture rename untouched.
    REQUIRE(assets::rename_asset(d, brick, "textures/brick_wall.png").ok());
    CHECK(assets::ReferenceIndex::build(d).users(brick).size() == 1);

    // Refusals change nothing.
    CHECK_FALSE(assets::rename_asset(d, unused, "audio/sfx/impact.wav").ok());   // exists
    CHECK_FALSE(assets::rename_asset(d, unused, "../escape.wav").ok());          // unsafe
    CHECK_FALSE(assets::rename_asset(d, unused, "audio/.hidden.wav").ok());      // hidden
    CHECK_FALSE(assets::rename_asset(d, unused, "audio/unused.ogg").ok());       // type change
    CHECK_FALSE(assets::rename_asset(d, door, "props/door.gltf").ok());          // companions
    CHECK(assets::rename_asset(d, door, "models/front_door.gltf").ok());         // same folder is fine
    CHECK(sfs::exists(p.root / "assets/audio/unused.wav"));

    // Delete removes source, .meta and the record.
    REQUIRE(assets::delete_asset(d, unused).ok());
    CHECK_FALSE(sfs::exists(p.root / "assets/audio/unused.wav"));
    CHECK_FALSE(sfs::exists(p.root / "assets/audio/unused.wav.meta"));
    CHECK(d.find(unused) == nullptr);
    CHECK_FALSE(assets::delete_asset(d, unused).ok());
}

TEST_CASE("asset trash: a whole folder with companions is one entry and restores with the same IDs (ADR-1051)") {
    Proj p;
    p.write("assets/enemies/goblin.png", "\x89PNG not really");
    p.write("assets/enemies/sounds/growl.wav", "RIFF1234");
    p.write("assets/enemies/model.bin", "buffer bytes"); // a companion file, not an asset
    p.write("assets/keep/other.wav", "RIFF5678");
    auto db = assets::AssetDatabase::open(p.root);
    REQUIRE(db.ok());
    auto& d = **db;
    const Uuid goblin = d.find_path("enemies/goblin.png")->uuid;
    const Uuid growl = d.find_path("enemies/sounds/growl.wav")->uuid;
    p.write("assets/materials/enemy.vmat", "{\"gamut_material\":1,\"base_color_texture\":\"" + goblin.to_string() + "\"}");
    REQUIRE(d.refresh().errors.empty());

    CHECK_FALSE(assets::trash_folder(d, "").ok());
    CHECK_FALSE(assets::trash_folder(d, "../outside").ok());
    CHECK_FALSE(assets::trash_folder(d, "missing").ok());

    std::size_t inside = 0; // goblin, growl and whatever the importers make of model.bin
    for (const auto& r : d.records()) inside += r.path.starts_with("enemies/");
    REQUIRE(inside >= 2);
    auto t = assets::trash_folder(d, "enemies");
    REQUIRE(t.ok());
    CHECK(t->folder);
    CHECK(t->original_path == "enemies");
    CHECK(t->assets == inside);
    CHECK(t->bytes > 0);
    CHECK(d.find(goblin) == nullptr);
    CHECK(d.find(growl) == nullptr);
    CHECK(d.find_path("keep/other.wav") != nullptr);
    CHECK_FALSE(sfs::exists(p.root / "assets/enemies"));
    CHECK(sfs::exists(assets::trash_dir(d) / t->id / "content/model.bin"));
    CHECK(sfs::exists(assets::trash_dir(d) / t->id / "content/goblin.png.meta"));

    auto list = assets::list_trash(d);
    REQUIRE(list.size() == 1);
    CHECK(list[0].folder);
    CHECK(list[0].assets == inside);
    CHECK(list[0].uuids.size() == inside);

    // A folder of the same name taken again blocks restore; restoring under another name works.
    p.write("assets/enemies/new.wav", "RIFF0000");
    REQUIRE(d.refresh().errors.empty());
    const auto blocked = assets::restore_from_trash(d, t->id);
    REQUIRE_FALSE(blocked.ok());
    CHECK(blocked.error().message.find("already exists") != std::string::npos);
    REQUIRE(assets::restore_from_trash(d, t->id, "enemies_old").ok());
    const auto* back = d.find_path("enemies_old/goblin.png");
    REQUIRE(back);
    CHECK(back->uuid == goblin);
    REQUIRE(d.find_path("enemies_old/sounds/growl.wav"));
    CHECK(d.find_path("enemies_old/sounds/growl.wav")->uuid == growl);
    CHECK(p.read("assets/enemies_old/model.bin") == "buffer bytes");
    CHECK(assets::ReferenceIndex::build(d).users(goblin).size() == 1);
    CHECK(assets::list_trash(d).empty());

    // An asset of the folder back in the project blocks a second restore.
    auto t2 = assets::trash_folder(d, "enemies_old");
    REQUIRE(t2.ok());
    p.write("assets/elsewhere/goblin.png", "\x89PNG");
    p.write("assets/elsewhere/goblin.png.meta", p.read(".gamut/trash/" + t2->id + "/content/goblin.png.meta"));
    REQUIRE(d.refresh().errors.empty());
    REQUIRE(d.find(goblin));
    const auto dup = assets::restore_from_trash(d, t2->id);
    REQUIRE_FALSE(dup.ok());
    CHECK(dup.error().message.find("back in the project") != std::string::npos);
    REQUIRE(assets::purge_trash(d, t2->id).ok());
    CHECK(assets::list_trash(d).empty());
}

TEST_CASE("asset trash: a .gltf or .obj takes its own .bin and .mtl companions and brings them back (ADR-1280)") {
    Proj p;
    p.write("assets/models/door.gltf",
            R"({"asset":{"version":"2.0"},"buffers":[{"uri":"door%20mesh.bin"},{"uri":"data:application/octet-stream;base64,AAAA"}],)"
            R"("images":[{"uri":"door.png"},{"uri":"../escape.png"},{"uri":"https://x/y.png"}]})");
    p.write("assets/models/door mesh.bin", "door buffer");
    p.write("assets/models/door.png", "\x89PNG not really");
    p.write("assets/models/shared.gltf", R"({"asset":{"version":"2.0"},"buffers":[{"uri":"common.bin"}]})");
    p.write("assets/models/other.gltf", R"({"asset":{"version":"2.0"},"buffers":[{"uri":"common.bin"}]})");
    p.write("assets/models/common.bin", "shared buffer");
    p.write("assets/props/crate.obj", "mtllib\tcrate.mtl \nmtllib missing.mtl\nv 0 0 0\n");
    p.write("assets/props/crate.mtl", "newmtl wood\nmap_Kd -s 1 1 1 tex/crate.png\nbump tex/none.png\n");
    p.write("assets/props/tex/crate.png", "\x89PNG not really");

    CHECK(assets::model_companions(p.root / "assets/models/door.gltf") == std::vector<std::string>{"door mesh.bin", "door.png"});
    CHECK(assets::model_companions(p.root / "assets/props/crate.obj") == std::vector<std::string>{"crate.mtl", "tex/crate.png"});
    CHECK(assets::model_companions(p.root / "assets/props/crate.mtl").empty());

    auto db = assets::AssetDatabase::open(p.root);
    REQUIRE(db.ok());
    auto& d = **db;
    const Uuid door = d.find_path("models/door.gltf")->uuid;
    const Uuid crate = d.find_path("props/crate.obj")->uuid;
    const Uuid shared = d.find_path("models/shared.gltf")->uuid;
    REQUIRE(d.find_path("models/door mesh.bin"));
    const Uuid door_bin = d.find_path("models/door mesh.bin")->uuid; // a file the database lists, kind Unknown

    // The .bin goes with the model; the texture is an asset of its own and stays.
    auto t = assets::trash_asset(d, door);
    REQUIRE(t.ok());
    CHECK(t->companions == std::vector<std::string>{"door mesh.bin"});
    CHECK(t->bytes > std::string("door buffer").size());
    CHECK_FALSE(sfs::exists(p.root / "assets/models/door mesh.bin"));
    CHECK(sfs::exists(p.root / "assets/models/door.png"));
    CHECK(sfs::exists(assets::trash_dir(d) / t->id / "companions/door mesh.bin"));
    const auto listed = assets::list_trash(d);
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].companions == t->companions);

    // Restoring under another folder puts the companion beside the model there.
    REQUIRE(assets::restore_from_trash(d, t->id, "archive/door.gltf").ok());
    CHECK(d.find(door) != nullptr);
    CHECK(p.read("assets/archive/door mesh.bin") == "door buffer");
    REQUIRE(d.find_path("archive/door mesh.bin"));
    CHECK(d.find_path("archive/door mesh.bin")->uuid == door_bin); // its .meta came back too

    // A buffer another model also uses stays where it is.
    auto ts = assets::trash_asset(d, shared);
    REQUIRE(ts.ok());
    CHECK(ts->companions.empty());
    CHECK(p.read("assets/models/common.bin") == "shared buffer");

    // The .mtl goes with the .obj; a restore whose companion path is taken refuses before moving.
    auto tc = assets::trash_asset(d, crate);
    REQUIRE(tc.ok());
    CHECK(tc->companions == std::vector<std::string>{"crate.mtl"});
    CHECK_FALSE(sfs::exists(p.root / "assets/props/crate.mtl"));
    p.write("assets/props/crate.mtl", "someone else's");
    const auto blocked = assets::restore_from_trash(d, tc->id);
    REQUIRE_FALSE(blocked.ok());
    CHECK(blocked.error().message.find("props/crate.mtl") != std::string::npos);
    CHECK_FALSE(sfs::exists(p.root / "assets/props/crate.obj"));
    sfs::remove(p.root / "assets/props/crate.mtl");
    REQUIRE(assets::restore_from_trash(d, tc->id).ok());
    CHECK(p.read("assets/props/crate.mtl").starts_with("newmtl wood"));

    // Delete for good takes the model's own companions too.
    REQUIRE(assets::delete_asset(d, crate).ok());
    CHECK_FALSE(sfs::exists(p.root / "assets/props/crate.mtl"));
    CHECK(sfs::exists(p.root / "assets/props/tex/crate.png"));
}

TEST_CASE("asset trash: delete keeps the ID, restore brings references back, purge removes for good (ADR-0177)") {
    Proj p;
    p.write("assets/textures/brick.png", "\x89PNG not really");
    p.write("assets/audio/hit.wav", "RIFF1234");
    auto db = assets::AssetDatabase::open(p.root);
    REQUIRE(db.ok());
    auto& d = **db;
    const Uuid brick = d.find_path("textures/brick.png")->uuid;
    const Uuid hit = d.find_path("audio/hit.wav")->uuid;
    p.write("assets/materials/wall.vmat", "{\"gamut_material\":1,\"base_color_texture\":\"" + brick.to_string() + "\"}");
    REQUIRE(d.refresh().errors.empty());
    CHECK(assets::list_trash(d).empty());

    auto t = assets::trash_asset(d, brick);
    REQUIRE(t.ok());
    CHECK(t->original_path == "textures/brick.png");
    CHECK(t->uuid == brick);
    CHECK(t->bytes > 0);
    CHECK(d.find(brick) == nullptr);
    CHECK_FALSE(sfs::exists(p.root / "assets/textures/brick.png"));
    CHECK_FALSE(sfs::exists(p.root / "assets/textures/brick.png.meta"));
    CHECK(sfs::exists(assets::trash_dir(d) / t->id / "brick.png"));
    CHECK(sfs::exists(assets::trash_dir(d) / t->id / "brick.png.meta"));
    CHECK_FALSE(assets::trash_asset(d, brick).ok());

    auto t2 = assets::trash_asset(d, hit);
    REQUIRE(t2.ok());
    auto list = assets::list_trash(d);
    REQUIRE(list.size() == 2);
    CHECK(list[0].deleted_unix >= list[1].deleted_unix);

    // The material's by-ID reference has no target while the texture is in the trash...
    CHECK(assets::ReferenceIndex::build(d).dependencies("assets/materials/wall.vmat").empty());
    // ...and works again after restore: same UUID, same path.
    REQUIRE(assets::restore_from_trash(d, t->id).ok());
    const auto* back = d.find_path("textures/brick.png");
    REQUIRE(back);
    CHECK(back->uuid == brick);
    CHECK(assets::ReferenceIndex::build(d).users(brick).size() == 1);
    CHECK_FALSE(sfs::exists(assets::trash_dir(d) / t->id));
    CHECK_FALSE(assets::restore_from_trash(d, t->id).ok());

    // Restoring onto a taken path is refused; restoring under another name works.
    p.write("assets/audio/hit.wav", "RIFFnew");
    REQUIRE(d.refresh().errors.empty());
    const auto blocked = assets::restore_from_trash(d, t2->id);
    REQUIRE_FALSE(blocked.ok());
    CHECK(blocked.error().message.find("already exists") != std::string::npos);
    CHECK_FALSE(assets::restore_from_trash(d, t2->id, "audio/hit_old.mp3").ok()); // extension change
    REQUIRE(assets::restore_from_trash(d, t2->id, "audio/hit_old.wav").ok());
    const auto* old = d.find_path("audio/hit_old.wav");
    REQUIRE(old);
    CHECK(old->uuid == hit);
    CHECK(p.read("assets/audio/hit_old.wav") == "RIFF1234");

    // Unsafe ids are refused; purge one and all.
    CHECK_FALSE(assets::restore_from_trash(d, "../../etc").ok());
    CHECK_FALSE(assets::purge_trash(d, "../x").ok());
    auto t3 = assets::trash_asset(d, old->uuid);
    REQUIRE(t3.ok());
    auto t4 = assets::trash_asset(d, brick);
    REQUIRE(t4.ok());
    REQUIRE(assets::purge_trash(d, t3->id).ok());
    CHECK(assets::list_trash(d).size() == 1);
    CHECK_FALSE(assets::purge_trash(d, t3->id).ok());
    REQUIRE(assets::purge_trash(d).ok());
    CHECK(assets::list_trash(d).empty());
}

TEST_CASE("asset folders: rename and move a folder with path rewrites, IDs and companions kept") {
    Proj p;
    p.write("assets/audio/hit.wav", "RIFF");
    p.write("assets/audio/sfx/jump.wav", "RIFF");
    p.write("assets/models/door.gltf", "{\"buffers\":[{\"uri\":\"door.bin\"}]}");
    p.write("assets/models/door.bin", "bin");
    p.write("assets/audio/notes.txt", "not an asset");
    auto db = assets::AssetDatabase::open(p.root);
    REQUIRE(db.ok());
    auto& d = **db;
    const Uuid hit = d.find_path("audio/hit.wav")->uuid;
    const Uuid jump = d.find_path("audio/sfx/jump.wav")->uuid;
    // A scene names both sounds by path; a script inside the folder names one with assets/.
    p.write("scenes/main.vscene", "{\"a\":\"audio/hit.wav\",\"b\":\"audio/sfx/jump.wav\",\"c\":\"audio/hit.wav.bak\"}");
    p.write("assets/audio/play.luau", "local s = 'assets/audio/sfx/jump.wav'\n");
    REQUIRE(d.refresh().errors.empty());

    // Refusals change nothing.
    CHECK_FALSE(assets::rename_folder(d, "audio", "audio/inner").ok()); // inside itself
    CHECK_FALSE(assets::rename_folder(d, "audio", "models").ok());       // exists
    CHECK_FALSE(assets::rename_folder(d, "audio", "../outside").ok());   // unsafe
    CHECK_FALSE(assets::rename_folder(d, "missing", "x").ok());          // not a folder
    CHECK_FALSE(assets::rename_folder(d, "audio", "audio").ok());        // same
    CHECK(sfs::exists(p.root / "assets/audio/hit.wav"));

    auto r = assets::rename_folder(d, "audio/", "game/sound");
    REQUIRE(r.ok());
    CHECK(r->from == "audio");
    CHECK(r->to == "game/sound");
    CHECK(r->moved >= 3); // hit.wav, sfx/jump.wav, play.luau (and notes.txt if registered)
    CHECK_FALSE(sfs::exists(p.root / "assets/audio"));
    CHECK(sfs::exists(p.root / "assets/game/sound/notes.txt")); // non-asset files move too
    REQUIRE(d.find_path("game/sound/hit.wav"));
    CHECK(d.find_path("game/sound/hit.wav")->uuid == hit);
    CHECK(d.find_path("game/sound/sfx/jump.wav")->uuid == jump);
    CHECK(sfs::exists(p.root / "assets/game/sound/hit.wav.meta"));
    const std::string scene = p.read("scenes/main.vscene");
    CHECK(scene.find("\"game/sound/hit.wav\"") != std::string::npos);
    CHECK(scene.find("\"game/sound/sfx/jump.wav\"") != std::string::npos);
    CHECK(scene.find("\"audio/hit.wav.bak\"") != std::string::npos); // not an asset path: untouched
    CHECK(p.read("assets/game/sound/play.luau").find("'assets/game/sound/sfx/jump.wav'") != std::string::npos);
    CHECK(std::ranges::find(r->rewritten, "assets/game/sound/play.luau") != r->rewritten.end());
    CHECK(std::ranges::find(r->rewritten, "scenes/main.vscene") != r->rewritten.end());

    // A .gltf moves with its buffer when its whole folder moves.
    auto m = assets::rename_folder(d, "models", "props");
    REQUIRE(m.ok());
    CHECK(sfs::exists(p.root / "assets/props/door.bin"));
    CHECK(d.find_path("props/door.gltf"));
}

TEST_CASE("reference graph: users to the left, dependencies to the right, nearest depth, limits (ADR-1152)") {
    Proj p;
    p.write("assets/textures/brick.png", "\x89PNG not really");
    p.write("assets/audio/hit.wav", "RIFF");
    auto db = assets::AssetDatabase::open(p.root);
    REQUIRE(db.ok());
    auto& d = **db;
    const Uuid brick = d.find_path("textures/brick.png")->uuid;
    p.write("assets/materials/wall.vmat", "{\"gamut_material\":1,\"base_color_texture\":\"" + brick.to_string() + "\"}");
    REQUIRE(d.refresh().errors.empty());
    const Uuid wall = d.find_path("materials/wall.vmat")->uuid;
    p.write("assets/prefabs/house.vprefab", "{\"entities\":[{\"material\":\"" + wall.to_string() + "\",\"sound\":\"audio/hit.wav\"}]}");
    REQUIRE(d.refresh().errors.empty());
    const Uuid house = d.find_path("prefabs/house.vprefab")->uuid;
    p.write("scenes/main.vscene", "{\"entities\":[{\"prefab\":\"" + house.to_string() + "\",\"material\":\"" + wall.to_string() + "\"}]}");
    REQUIRE(d.refresh().errors.empty());
    const auto idx = assets::ReferenceIndex::build(d);

    // Centred on the material: the prefab and the scene use it (the scene directly, so depth -1
    // even though it also reaches it through the prefab); it uses the texture.
    auto g = assets::reference_graph(idx, d, "assets/materials/wall.vmat");
    REQUIRE_FALSE(g.nodes.empty());
    CHECK(g.nodes[0].file == "assets/materials/wall.vmat");
    CHECK(g.nodes[0].asset == wall);
    CHECK(g.nodes[0].depth == 0);
    const std::size_t house_i = g.find("assets/prefabs/house.vprefab");
    const std::size_t scene_i = g.find("scenes/main.vscene");
    const std::size_t brick_i = g.find("assets/textures/brick.png");
    REQUIRE(house_i != static_cast<std::size_t>(-1));
    REQUIRE(scene_i != static_cast<std::size_t>(-1));
    REQUIRE(brick_i != static_cast<std::size_t>(-1));
    CHECK(g.nodes[house_i].depth == -1);
    CHECK(g.nodes[scene_i].depth == -1);
    CHECK(g.nodes[scene_i].asset.is_nil()); // scenes/ is not under assets/
    CHECK(g.nodes[brick_i].depth == 1);
    CHECK(g.find("assets/audio/hit.wav") == static_cast<std::size_t>(-1)); // a sibling dependency, not on either side
    CHECK(g.min_depth() == -1);
    CHECK(g.max_depth() == 1);
    const auto has_edge = [&](std::size_t u, std::size_t t) {
        return std::any_of(g.edges.begin(), g.edges.end(), [&](const assets::ReferenceGraphEdge& e) { return e.user == u && e.target == t; });
    };
    CHECK(has_edge(house_i, 0));
    CHECK(has_edge(scene_i, 0));
    CHECK(has_edge(scene_i, house_i)); // found while walking users two steps out
    CHECK(has_edge(0, brick_i));
    CHECK_FALSE(g.truncated);

    // Centred on the scene: two levels of dependencies, sound by path.
    auto s = assets::reference_graph(idx, d, "scenes/main.vscene", 2, 2);
    CHECK(s.nodes.size() == 5);
    CHECK(s.nodes[s.find("assets/textures/brick.png")].depth == 2);
    CHECK(s.nodes[s.find("assets/audio/hit.wav")].depth == 2);
    CHECK(s.min_depth() == 0);
    const auto by_path = std::find_if(s.edges.begin(), s.edges.end(),
                                      [&](const assets::ReferenceGraphEdge& e) { return e.target == s.find("assets/audio/hit.wav"); });
    REQUIRE(by_path != s.edges.end());
    CHECK(by_path->by_path);

    // Depth limits and the node cap.
    CHECK(assets::reference_graph(idx, d, "scenes/main.vscene", 0, 1).nodes.size() == 3);
    auto capped = assets::reference_graph(idx, d, "scenes/main.vscene", 2, 2, 2);
    CHECK(capped.nodes.size() == 2);
    CHECK(capped.truncated);
    // A file nothing names is a graph of one.
    CHECK(assets::reference_graph(idx, d, "assets/nothing.txt").nodes.size() == 1);
}

TEST_CASE("asset references: .gltf and .obj models list the files beside them (ADR-1356)") {
    Proj p;
    sfs::create_directories(p.root / "assets" / "models" / "tex");
    p.write("assets/models/tex/robot_albedo.png", "\x89PNG not really");
    p.write("assets/models/robot.bin", "buffers");
    p.write("assets/models/robot.gltf",
            "{\"asset\":{\"version\":\"2.0\"},\"buffers\":[{\"uri\":\"robot.bin\",\"byteLength\":7}],"
            "\"images\":[{\"uri\":\"tex/robot_albedo.png\"},{\"uri\":\"data:image/png;base64,AAAA\"}]}");
    p.write("assets/models/crate_diffuse.png", "\x89PNG not really");
    p.write("assets/models/crate.mtl", "newmtl crate\nmap_Kd crate_diffuse.png\n");
    p.write("assets/models/crate.obj", "mtllib crate.mtl\nv 0 0 0\n");
    p.write("assets/textures/lonely.png", "\x89PNG not really");
    auto db = assets::AssetDatabase::open(p.root);
    REQUIRE(db.ok());
    auto& d = **db;
    const auto idx = assets::ReferenceIndex::build(d);
    const Uuid albedo = d.find_path("models/tex/robot_albedo.png")->uuid;
    const Uuid crate_tex = d.find_path("models/crate_diffuse.png")->uuid;

    const auto users = idx.users(albedo);
    REQUIRE(users.size() == 1);
    CHECK(users[0].file == "assets/models/robot.gltf");
    CHECK(users[0].by_model);
    CHECK_FALSE(users[0].by_path);
    const auto deps = idx.dependencies("assets/models/robot.gltf");
    CHECK(deps.size() == 2); // the .bin buffer and the texture; the data: URI is not a file
    const auto crate = idx.users(crate_tex);
    REQUIRE(crate.size() == 1);
    CHECK(crate[0].file == "assets/models/crate.obj"); // through its .mtl library
    CHECK(crate[0].by_model);

    // Model textures are no longer "unreferenced"; a texture nothing names still is.
    const auto unref = idx.unreferenced(d);
    CHECK(std::find(unref.begin(), unref.end(), albedo) == unref.end());
    CHECK(std::find(unref.begin(), unref.end(), crate_tex) == unref.end());
    CHECK(std::find(unref.begin(), unref.end(), d.find_path("textures/lonely.png")->uuid) != unref.end());

    // The Reference Viewer graph shows the model's textures as its dependencies.
    const auto g = assets::reference_graph(idx, d, "assets/models/robot.gltf");
    const bool has_albedo = std::any_of(g.nodes.begin(), g.nodes.end(),
                                        [](const auto& n) { return n.file == "assets/models/tex/robot_albedo.png"; });
    CHECK(has_albedo);

    // Renaming a texture rewrites the model's folder-relative name: the glTF image URI, and the
    // map line in the OBJ's .mtl library.
    auto r = assets::rename_asset(d, albedo, "models/tex/robot_base.png");
    REQUIRE(r.ok());
    REQUIRE(r->rewritten.size() == 1);
    CHECK(r->rewritten[0] == "assets/models/robot.gltf");
    const std::string gltf = p.read("assets/models/robot.gltf");
    CHECK(gltf.find("\"tex/robot_base.png\"") != std::string::npos);
    CHECK(gltf.find("robot_albedo") == std::string::npos);
    CHECK(gltf.find("\"robot.bin\"") != std::string::npos);
    auto r2 = assets::rename_asset(d, crate_tex, "models/crate_wood.png");
    REQUIRE(r2.ok());
    REQUIRE(r2->rewritten.size() == 1);
    CHECK(r2->rewritten[0] == "assets/models/crate.mtl");
    CHECK(p.read("assets/models/crate.mtl") == "newmtl crate\nmap_Kd crate_wood.png\n");
    const auto after = assets::ReferenceIndex::build(d);
    CHECK(after.users(albedo).size() == 1); // same ID, still named by the model
    CHECK(after.users(crate_tex).size() == 1);

    // Moving it out of the model's folder would need "../": the name is left as it was.
    auto r3 = assets::rename_asset(d, albedo, "textures/robot_base.png");
    REQUIRE(r3.ok());
    CHECK(r3->rewritten.empty());
}

namespace {

void put32(std::string& s, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) s += static_cast<char>((v >> (8 * i)) & 0xFF);
}
std::uint32_t get32(const std::string& s, std::size_t at) {
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(static_cast<unsigned char>(s[at + i])) << (8 * i);
    return v;
}
// A glTF 2 binary: header, the JSON chunk (space padded) and a BIN chunk.
std::string make_glb(std::string json, const std::string& bin) {
    while (json.size() % 4) json += ' ';
    std::string out;
    put32(out, 0x46546C67u);
    put32(out, 2);
    put32(out, static_cast<std::uint32_t>(12 + 8 + json.size() + 8 + bin.size()));
    put32(out, static_cast<std::uint32_t>(json.size()));
    put32(out, 0x4E4F534Au);
    out += json;
    put32(out, static_cast<std::uint32_t>(bin.size()));
    put32(out, 0x004E4942u);
    out += bin;
    return out;
}

} // namespace

TEST_CASE("asset references: a .glb lists external textures and rename rewrites its JSON chunk (ADR-1535)") {
    Proj p;
    sfs::create_directories(p.root / "assets" / "models" / "tex");
    p.write("assets/models/tex/hero_albedo.png", "\x89PNG not really");
    const std::string bin("\x01\x02\x03\x04\x00\xFF\x7F\x80", 8);
    p.write("assets/models/hero.glb",
            make_glb("{\"asset\":{\"version\":\"2.0\"},\"buffers\":[{\"byteLength\":8}],"
                     "\"images\":[{\"uri\":\"tex/hero_albedo.png\"},{\"uri\":\"gone.png\"},{\"bufferView\":0,\"mimeType\":\"image/png\"}]}",
                     bin));
    p.write("assets/models/packed.glb", make_glb("{\"asset\":{\"version\":\"2.0\"}}", bin));
    p.write("assets/models/broken.glb", "glTF but not really a binary glTF file");

    CHECK(assets::model_companions(p.root / "assets/models/hero.glb") == std::vector<std::string>{"tex/hero_albedo.png"});
    CHECK(assets::model_companions(p.root / "assets/models/packed.glb").empty());
    CHECK(assets::model_companions(p.root / "assets/models/broken.glb").empty());

    auto db = assets::AssetDatabase::open(p.root);
    REQUIRE(db.ok());
    auto& d = **db;
    const Uuid albedo = d.find_path("models/tex/hero_albedo.png")->uuid;
    const auto idx = assets::ReferenceIndex::build(d);
    const auto users = idx.users(albedo);
    REQUIRE(users.size() == 1);
    CHECK(users[0].file == "assets/models/hero.glb");
    CHECK(users[0].by_model);
    const auto unref = idx.unreferenced(d);
    CHECK(std::find(unref.begin(), unref.end(), albedo) == unref.end());

    // Renaming the texture rewrites the URI inside the binary; the BIN chunk is kept byte for byte
    // and the lengths stay consistent (the new name is longer, so the chunk grows and re-pads).
    auto r = assets::rename_asset(d, albedo, "models/tex/hero_base_color.png");
    REQUIRE(r.ok());
    REQUIRE(r->rewritten.size() == 1);
    CHECK(r->rewritten[0] == "assets/models/hero.glb");
    const auto bytes = fs::read_binary(p.root / "assets/models/hero.glb");
    REQUIRE(bytes.ok());
    const std::string glb(bytes->begin(), bytes->end());
    CHECK(get32(glb, 8) == glb.size());
    const std::uint32_t json_len = get32(glb, 12);
    CHECK(json_len % 4 == 0);
    const std::string json = glb.substr(20, json_len);
    CHECK(json.find("\"tex/hero_base_color.png\"") != std::string::npos);
    CHECK(json.find("hero_albedo") == std::string::npos);
    REQUIRE(glb.size() == 20 + json_len + 8 + bin.size());
    CHECK(get32(glb, 20 + json_len) == bin.size());
    CHECK(glb.substr(28 + json_len) == bin);
    CHECK(assets::model_companions(p.root / "assets/models/hero.glb") == std::vector<std::string>{"tex/hero_base_color.png"});

    // A .glb naming a file beside it stays in its folder; a self-contained one moves freely.
    CHECK_FALSE(assets::rename_asset(d, d.find_path("models/hero.glb")->uuid, "textures/hero.glb").ok());
    CHECK(assets::rename_asset(d, d.find_path("models/packed.glb")->uuid, "textures/packed.glb").ok());
}
