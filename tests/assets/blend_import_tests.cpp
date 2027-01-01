// SPDX-License-Identifier: Apache-2.0
// .blend import through Blender (ADR-1157). Blender is not installed on CI, so a shell script
// stands in for it: it answers --version and copies a test .glb to the output path the real
// exporter would write. The script checks the arguments Gamut passes; the export script itself
// is checked for the calls it must make.
#include "doctest.h"
#include "gltf_writer.hpp"
#include "gamut/assets/blend_import.hpp"
#include "gamut/assets/database.hpp"

#include <filesystem>
#include <format>
#include <fstream>
#include <ostream>

using namespace gamut;
using namespace gamut::assets;

TEST_CASE("blend import: Blender version output, file headers and exporter arguments (ADR-1157)") {
    auto v = parse_blender_version("Blender 4.2.1 LTS\n\tbuild date: 2024-08-19\n");
    REQUIRE(v.ok());
    CHECK(v->major == 4);
    CHECK(v->minor == 2);
    CHECK(v->version == "4.2.1");
    auto five = parse_blender_version("Color management: using fallback mode\nBlender 5.0.0 Alpha\n");
    REQUIRE(five.ok());
    CHECK(five->major == 5);
    CHECK_FALSE(parse_blender_version("Python 3.11.9").ok());
    CHECK_FALSE(parse_blender_version("Blender (hash unknown)").ok());

    const std::uint8_t plain[] = {'B', 'L', 'E', 'N', 'D', 'E', 'R', '-', 'v', '4'};
    const std::uint8_t zstd[] = {0x28, 0xB5, 0x2F, 0xFD, 0, 0};
    const std::uint8_t glb[] = {'g', 'l', 'T', 'F'};
    CHECK(looks_like_blend(plain));
    CHECK(looks_like_blend(zstd));
    CHECK_FALSE(looks_like_blend(glb));
    CHECK_FALSE(looks_like_blend(std::span<const std::uint8_t>()));

    BlenderInfo b{"/opt/blender/blender", "4.2.1", 4, 2};
    BlendExportOptions o;
    o.lights = false;
    const auto args = blend_export_args(b, "in/hero.blend", "out/hero.glb", o);
    REQUIRE(args.size() == 11);
    CHECK(args[0] == b.path);
    CHECK(args[1] == "--background");
    CHECK(args[2] == "--factory-startup");
    CHECK(args[5] == fs::Path("in/hero.blend").string()); // the file loads before the script runs
    CHECK(args[6] == "--python-expr");
    CHECK(args[8] == "--");
    CHECK(args[9] == fs::Path("out/hero.glb").string());
    auto opts = json::parse(args[10]);
    REQUIRE(opts.ok());
    CHECK((*opts)["export_format"].as_string_or("") == "GLB");
    CHECK((*opts)["export_yup"].as_bool(false));
    CHECK_FALSE((*opts)["export_lights"].as_bool(true));
    CHECK((*opts)["export_apply"].as_bool(false));
    const std::string script = blend_export_script();
    CHECK(script.find("bpy.ops.export_scene.gltf(filepath=out") != std::string::npos);
    CHECK(script.find("sys.argv.index('--')") != std::string::npos);

    // No Blender anywhere: a clear message that says where to set it.
    set_blender_path("/no/such/blender");
    auto missing = find_blender();
    REQUIRE_FALSE(missing.ok());
    CHECK(missing.error().message.find("Preferences") != std::string::npos);
    set_blender_path({});
}

#if !defined(_WIN32)
namespace {
struct Dir {
    fs::Path path;
    explicit Dir(const char* name) {
        path = std::filesystem::temp_directory_path() / std::format("{}_{}", name, Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path);
    }
    ~Dir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};
void write(const fs::Path& p, const std::string& s) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}
// A stand-in Blender: `version` for --version; then it checks the arguments and copies `glb`
// (or fails like a Python exception with exit code 3).
fs::Path fake_blender(const fs::Path& dir, const std::string& version, const fs::Path& glb, bool fail = false) {
    const fs::Path p = dir / "blender";
    write(p, std::format(R"(#!/bin/sh
if [ "$1" = "--version" ]; then echo "Blender {}"; exit 0; fi
[ "$1" = "--background" ] || {{ echo "missing --background"; exit 9; }}
case "$5" in *.blend) ;; *) echo "no blend file"; exit 9;; esac
while [ $# -gt 0 ]; do if [ "$1" = "--" ]; then shift; break; fi; shift; done
{}
cp "{}" "$1"
)",
                         version, fail ? "echo 'Traceback (most recent call last):'; echo 'RuntimeError: glTF export failed'; exit 3" : "",
                         glb.string()));
    std::filesystem::permissions(p, std::filesystem::perms::owner_all);
    return p;
}
} // namespace

TEST_CASE("blend import: a .blend becomes a model through Blender's glTF export (ADR-1157)") {
    Dir dir("gamut_blend");
    test::GltfFixture fx;
    const auto glb = fx.glb();
    std::filesystem::create_directories(dir.path);
    {
        std::ofstream out(dir.path / "fixture.glb", std::ios::binary);
        out.write(reinterpret_cast<const char*>(glb.data()), static_cast<std::streamsize>(glb.size()));
    }
    const fs::Path blend = dir.path / "project" / "assets" / "models" / "hero.blend";
    write(blend, "BLENDER-v402 not a real file");

    SUBCASE("found, converted and imported") {
        set_blender_path(fake_blender(dir.path, "4.2.1 LTS", dir.path / "fixture.glb").string());
        auto found = find_blender();
        REQUIRE(found.ok());
        CHECK(found->version == "4.2.1");
        ImportResult res;
        auto model = import_blend(blend, {}, &res);
        REQUIRE_MESSAGE(model.ok(), model.error().message);
        CHECK_FALSE(model->meshes.empty());
        REQUIRE_FALSE(res.warnings.empty());
        CHECK(res.warnings.front().find("Blender 4.2.1") != std::string::npos);

        // Through the asset database, like any model.
        CHECK(kind_for_extension(".blend") == AssetKind::Model);
        auto db = AssetDatabase::open(dir.path / "project");
        REQUIRE(db.ok());
        const AssetRecord* rec = (*db)->find_path("models/hero.blend");
        REQUIRE(rec);
        CHECK(rec->kind == AssetKind::Model);
        auto imported = (*db)->import(rec->uuid);
        REQUIRE_MESSAGE(imported.ok(), imported.error().message);
        auto loaded = (*db)->load_model(rec->uuid);
        REQUIRE(loaded.ok());
        CHECK(loaded->meshes.size() == model->meshes.size());
    }
    SUBCASE("Blender's error reaches the message") {
        set_blender_path(fake_blender(dir.path, "4.1.0", dir.path / "fixture.glb", true).string());
        auto model = import_blend(blend, {});
        REQUIRE_FALSE(model.ok());
        CHECK(model.error().message.find("exit code 3") != std::string::npos);
        CHECK(model.error().message.find("glTF export failed") != std::string::npos);
    }
    SUBCASE("Blender 2.x is refused") {
        set_blender_path(fake_blender(dir.path, "2.93.18", dir.path / "fixture.glb").string());
        auto model = import_blend(blend, {});
        REQUIRE_FALSE(model.ok());
        CHECK(model.error().message.find("3.0 or newer") != std::string::npos);
    }
    SUBCASE("a file that is not a .blend is refused before Blender runs") {
        const fs::Path fake = dir.path / "fake.blend";
        write(fake, "glTF");
        auto model = import_blend(fake, {});
        REQUIRE_FALSE(model.ok());
        CHECK(model.error().message.find("not a Blender file") != std::string::npos);
    }
    set_blender_path({});
}
#endif
