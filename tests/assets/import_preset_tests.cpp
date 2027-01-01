// SPDX-License-Identifier: Apache-2.0
// Import presets and per-folder import defaults (ADR-0605).
#include "doctest.h"
#include "gamut/assets/database.hpp"
#include "gamut/assets/import_presets.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/core/hash.hpp"

#include <filesystem>
#include <ostream>

using namespace gamut;
using namespace gamut::assets;
namespace sfs = std::filesystem;

namespace {
struct Dir {
    sfs::path path;
    explicit Dir(const char* tag)
        : path(sfs::temp_directory_path() / (std::string("gamut_presets_") + tag + "_" + Uuid::generate().to_string().substr(0, 8))) {
        sfs::create_directories(path / "assets");
    }
    ~Dir() {
        std::error_code ec;
        sfs::remove_all(path, ec);
    }
};
void touch(const sfs::path& p) {
    sfs::create_directories(p.parent_path());
    REQUIRE(fs::write_text_atomic(p, "not really a png"));
}
} // namespace

TEST_CASE("import presets: save keeps only changed settings, list, find, delete") {
    Dir d("save");
    TextureImportSettings pixel;
    pixel.nearest = true;
    pixel.mipmaps = false;
    REQUIRE(save_import_preset(d.path, {"Pixel Art", "texture", pixel.to_json()}));
    auto found = find_import_preset(d.path, "Pixel Art");
    REQUIRE(found);
    CHECK(found->importer == "texture");
    CHECK(found->settings.size() == 2);
    CHECK(found->settings["filter"].as_string() == "nearest");
    CHECK_FALSE(found->settings["mipmaps"].as_bool(true));
    CHECK(sfs::exists(d.path / "import_presets" / "pixel_art.json"));

    ModelImportSettings props;
    props.clips.push_back({});
    props.clips.back().source = "Take 001";
    props.skeleton_migrations = {"rig.json"};
    REQUIRE(save_import_preset(d.path, {"Props", "gltf", props.to_json()}));
    CHECK(list_import_presets(d.path).size() == 2);
    CHECK(list_import_presets(d.path, "gltf").size() == 1);
    CHECK(list_import_presets(d.path, "gltf")[0].settings.size() == 0);

    CHECK_FALSE(save_import_preset(d.path, {"Pixel Art", "gltf", props.to_json()})); // name taken by a texture preset
    CHECK_FALSE(save_import_preset(d.path, {"pixel art", "texture", pixel.to_json()})); // same file name
    CHECK_FALSE(save_import_preset(d.path, {"../evil", "texture", pixel.to_json()}));
    CHECK_FALSE(save_import_preset(d.path, {"Audio", "audio", json::Value::object()}));
    CHECK_FALSE(find_import_preset(d.path, "pixel art")); // names match exactly

    std::vector<std::string> problems;
    REQUIRE(fs::write_text_atomic(d.path / "import_presets" / "broken.json", "{"));
    CHECK(list_import_presets(d.path, {}, &problems).size() == 2);
    CHECK(problems.size() == 1);

    REQUIRE(delete_import_preset(d.path, "Props"));
    CHECK_FALSE(find_import_preset(d.path, "Props"));
    CHECK_FALSE(delete_import_preset(d.path, "Props"));
}

TEST_CASE("import presets: folder defaults apply to new assets in the folder and below") {
    Dir d("folder");
    TextureImportSettings pixel;
    pixel.nearest = true;
    pixel.mipmaps = false;
    REQUIRE(save_import_preset(d.path, {"Pixel Art", "texture", pixel.to_json()}));
    sfs::create_directories(d.path / "assets" / "sprites" / "enemies");
    touch(d.path / "assets" / "old.png");
    {
        auto db = AssetDatabase::open(d.path);
        REQUIRE(db);
    }
    REQUIRE(set_folder_import_default(d.path, "sprites", "texture", "Pixel Art"));
    CHECK(folder_import_defaults(d.path, "sprites")["texture"].as_string() == "Pixel Art");
    const auto fd = folder_default_for(d.path, "sprites/enemies/slime.png", "texture");
    REQUIRE(fd);
    CHECK(fd->folder == "sprites");
    CHECK_FALSE(folder_default_for(d.path, "slime.png", "texture"));
    CHECK_FALSE(folder_default_for(d.path, "sprites/enemies/slime.glb", "gltf"));

    touch(d.path / "assets" / "sprites" / "enemies" / "slime.png");
    touch(d.path / "assets" / "sprites" / "enemies" / "slime_n.png");
    touch(d.path / "assets" / "photo.png");
    auto db = AssetDatabase::open(d.path);
    REQUIRE(db);
    const auto* slime = (*db)->find_path("sprites/enemies/slime.png");
    REQUIRE(slime);
    const auto s = TextureImportSettings::from_json(slime->settings);
    CHECK(s.nearest);
    CHECK_FALSE(s.mipmaps);
    CHECK(s.srgb);
    // The preset leaves sRGB alone, so a normal map keeps its linear colour.
    const auto n = TextureImportSettings::from_json((*db)->find_path("sprites/enemies/slime_n.png")->settings);
    CHECK(n.nearest);
    CHECK_FALSE(n.srgb);
    CHECK_FALSE(TextureImportSettings::from_json((*db)->find_path("photo.png")->settings).nearest);
    // Assets that already had a .meta keep their settings.
    CHECK_FALSE(TextureImportSettings::from_json((*db)->find_path("old.png")->settings).nearest);

    // A nearer folder wins; clearing removes the file.
    TextureImportSettings smooth;
    smooth.max_size = 512;
    REQUIRE(save_import_preset(d.path, {"Small", "texture", smooth.to_json()}));
    REQUIRE(set_folder_import_default(d.path, "sprites/enemies", "texture", "Small"));
    CHECK(folder_default_for(d.path, "sprites/enemies/boss.png", "texture")->preset == "Small");
    REQUIRE(set_folder_import_default(d.path, "sprites/enemies", "texture", ""));
    CHECK_FALSE(sfs::exists(d.path / "assets" / "sprites" / "enemies" / ".importdefaults.json"));
    CHECK(folder_default_for(d.path, "sprites/enemies/boss.png", "texture")->preset == "Pixel Art");

    CHECK_FALSE(set_folder_import_default(d.path, "../outside", "texture", "Small"));
    CHECK_FALSE(set_folder_import_default(d.path, "missing", "texture", "Small"));
    // A default naming a missing preset changes nothing.
    REQUIRE(set_folder_import_default(d.path, "", "texture", "Gone"));
    const json::Value base = TextureImportSettings{}.to_json();
    CHECK(settings_with_folder_default(d.path, "x.png", "texture", base) == base);
}

TEST_CASE("import presets: merge and diff") {
    json::Value base = json::Value::object();
    base.set("a", 1);
    base.set("b", 2);
    json::Value over = json::Value::object();
    over.set("b", 3);
    over.set("c", 4);
    const json::Value m = merge_settings(base, over);
    CHECK(m["a"].as_int() == 1);
    CHECK(m["b"].as_int() == 3);
    CHECK(m["c"].as_int() == 4);
    CHECK(settings_diff("texture", TextureImportSettings{}.to_json()).size() == 0);
    CHECK(import_preset_slug("Hero Props-2") == "hero_props-2");
}
