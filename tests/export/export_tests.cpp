// SPDX-License-Identifier: Apache-2.0
// `gamut export`: a project becomes a pack that the player's packaged mode can run without
// sources, importers or loose files. These tests need no GPU: they check the pack contents,
// packaged asset loading (cooked texture + model), scenes, scripts and audio read through the mount.
#include "../assets/gltf_writer.hpp"
#include "doctest.h"
#include "gamut/assets/database.hpp"
#include "gamut/assets/shipped_textures.hpp"
#include "gamut/assets/material.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/core/build_info.hpp"
#include "gamut/core/pack.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/player/bundle.hpp"
#include "gamut/player/export.hpp"
#include "gamut/player/export_presets.hpp"
#include "gamut/player/player.hpp"
#include "gamut/player/video.hpp"
#include "gamut/project/project.hpp"
#include "gamut/render/image.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/shadercompiler/shader_compiler.hpp"
#include "gamut/terrain/terrain.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/script/script.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ostream>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <filesystem>
#include <cstring>
#include <functional>
#include <map>

using namespace gamut;

namespace {

struct TempDir {
    fs::Path path;
    explicit TempDir(const char* name) {
        path = std::filesystem::temp_directory_path() / (std::string(name) + "_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        fs::unmount_all();
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void write_bytes(const fs::Path& p, const std::vector<std::uint8_t>& b) {
    std::filesystem::create_directories(p.parent_path());
    REQUIRE(fs::write_atomic(p, b).ok());
}

// A 2D template project plus a textured glTF model and a standalone texture, so the export
// contains every asset kind: cooked textures/models, scripts, audio, scenes.
fs::Path make_project(const fs::Path& root) {
    const fs::Path dir = root / "src";
    auto proj = project::Project::create(dir, "Export Test!", "2d");
    REQUIRE(proj.ok());
    test::GltfFixture fx;
    write_bytes(dir / "assets" / "models" / "quad.bin", fx.bin);
    auto png = render::encode_png(render::make_checker(32, 4, 0xff0000ffu, 0xff00ff00u));
    REQUIRE(png.ok());
    write_bytes(dir / "assets" / "models" / "albedo.png", *png);
    write_bytes(dir / "assets" / "textures" / "logo.png", *png);
    fx.add_texture("albedo.png");
    fx.set_buffer_uri("quad.bin");
    REQUIRE(fs::write_text_atomic(dir / "assets" / "models" / "quad.gltf", json::stringify(fx.doc)).ok());
    return dir;
}

} // namespace

TEST_CASE("export: executable names are file-system safe") {
    CHECK(player::executable_base_name("Export Test!") == "Export_Test");
    CHECK(player::executable_base_name("  My   Game 2 ") == "My_Game_2");
    CHECK(player::executable_base_name("../../etc") == "etc");
    CHECK(player::executable_base_name("***") == "Game");
    CHECK(player::executable_base_name("v1.2-beta") == "v1.2-beta");
    // Windows device names cannot be file names, with any extension or case (ADR-1389).
    CHECK(player::executable_base_name("Con") == "Con_");
    CHECK(player::executable_base_name("nul") == "nul_");
    CHECK(player::executable_base_name("COM1") == "COM1_");
    CHECK(player::executable_base_name("lpt9.v2") == "lpt9_.v2");
    CHECK(player::executable_base_name("Console") == "Console");
    CHECK(player::executable_base_name("COM0") == "COM0");
    CHECK(player::third_party_notices().find("Jolt Physics") != std::string_view::npos);
    CHECK(player::third_party_notices().find("Box2D") != std::string_view::npos);
    CHECK(player::third_party_notices().find("Recast & Detour") != std::string_view::npos);
    CHECK(player::third_party_notices().find("Luau") != std::string_view::npos);
    CHECK(player::third_party_notices().find("Dear ImGui") != std::string_view::npos);
    CHECK(player::third_party_notices().find("SIL OPEN FONT LICENSE") != std::string_view::npos);
    CHECK(player::third_party_notices().find("Permission is hereby granted") != std::string_view::npos);
}

TEST_CASE("export: pack contains cooked assets and runs in packaged mode") {
    TempDir tmp("gamut_export");
    const fs::Path src = make_project(tmp.path);
    const fs::Path out = tmp.path / "out";
    REQUIRE(fs::write_text_atomic(src / "CREDITS.md", "# Asset credits\n\n- Rock by Someone (CC BY 4.0)\n").ok());

    player::ExportOptions o;
    o.project = src;
    o.output = out;
    o.include_player = false;
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    // quad.gltf, albedo.png, logo.png and the 2D template's 11 sprite textures (assets/textures/nocode/).
    CHECK(r->cooked_assets == 14);
    CHECK(r->executable.empty());
    CHECK(std::filesystem::is_regular_file(out / "game" / "game.vpak"));
    CHECK(std::filesystem::is_regular_file(out / "THIRD_PARTY_NOTICES.txt"));
    CHECK(fs::read_text(out / "CREDITS.md").value().find("Rock by Someone") != std::string::npos);
    auto manifest = json::parse(fs::read_text(out / "export.json").value());
    REQUIRE(manifest.ok());
    CHECK((*manifest)["name"].as_string() == "Export Test!");
    CHECK((*manifest)["files"].size() == r->files);

    auto pk = pack::Pack::open(r->pack);
    REQUIRE(pk.ok());
    CHECK((*pk)->contains("gamut.project"));
    CHECK((*pk)->contains("scenes/main.vscene"));
    CHECK((*pk)->contains("assets/scripts/platformer.luau"));
    CHECK((*pk)->contains("assets/audio/jump.wav"));
    CHECK((*pk)->contains(".gamut/assets.index.json"));
    // Sources of cooked kinds, .meta sidecars and the import cache of the source project stay out.
    for (const auto& e : (*pk)->entries()) {
        CHECK_FALSE(e.path.ends_with(".png"));
        CHECK_FALSE(e.path.ends_with(".gltf"));
        CHECK_FALSE(e.path.ends_with(".meta"));
    }

    // Packaged mode: a fresh folder holding only the pack, mounted like the player does.
    const fs::Path game = tmp.path / "shipped" / "game";
    std::filesystem::create_directories(game);
    std::filesystem::copy_file(r->pack, game / "game.vpak");
    auto shipped = pack::Pack::open(game / "game.vpak");
    REQUIRE(shipped.ok());
    fs::mount(game, *shipped);
    REQUIRE(project::Project::is_project_dir(game));
    auto proj = project::Project::open(game);
    REQUIRE(proj.ok());
    CHECK(proj->settings().name == "Export Test!");
    CHECK(proj->scenes() == std::vector<std::string>{"scenes/main.vscene"});

    auto db = assets::AssetDatabase::open_packaged(game);
    REQUIRE(db.ok());
    CHECK((*db)->packaged());
    const auto* logo = (*db)->find_path("textures/logo.png");
    REQUIRE(logo);
    auto tex = (*db)->load_texture(logo->uuid);
    REQUIRE(tex.ok());
    REQUIRE(tex->mips.size() == 6); // 32x32 down to 1x1
    CHECK(tex->mips[0].width == 32);
    CHECK(tex->mips[0].height == 32);
    const auto* model = (*db)->find_path("models/quad.gltf");
    REQUIRE(model);
    auto m = (*db)->load_model(model->uuid);
    REQUIRE(m.ok());
    CHECK(m->meshes.size() == 1);
    CHECK(m->textures.size() == 1);
    // The skeleton comes from the small .vskel sidecar export writes next to each model.
    CHECK(fs::exists((*db)->skeleton_path(model->uuid)));
    auto skel = (*db)->load_model_skeleton(model->uuid);
    REQUIRE(skel.ok());
    CHECK(skel->textures.empty());
    CHECK(skel->nodes.size() == m->nodes.size());
    CHECK(skel->meshes.size() == m->meshes.size());
    CHECK(skel->meshes[0].data.vertices.empty());
    const auto imported = (*db)->import_all();
    CHECK(imported.imported + imported.failed + imported.up_to_date == 0);
    CHECK_FALSE((*db)->set_settings(logo->uuid, json::Value::object()).ok());
    CHECK_FALSE(std::filesystem::exists(game / ".gamut")); // nothing written next to the pack

    project::register_components();
    scene::Scene scene;
    REQUIRE(scene.load_file(game / "scenes" / "main.vscene").ok());
    CHECK(scene.find_by_name("Player") != scene::kNullEntity);

    // Scripts load from the pack.
    script::HostOptions so;
    so.assets_root = (*db)->assets_dir();
    auto host = script::ScriptHost::create(so);
    REQUIRE(host.ok());
    CHECK((*host)->describe("scripts/platformer.luau").ok());

    // Audio clips decode from the pack (memory VFS) and mix to non-silent output.
    audio::EngineOptions ao;
    ao.assets_root = (*db)->assets_dir();
    ao.null_device = true;
    auto eng = audio::AudioEngine::create(ao);
    REQUIRE(eng.ok());
    REQUIRE((*eng)->play_one_shot("audio/coin.wav").ok());
    std::vector<float> buf(2048 * (*eng)->channels());
    (*eng)->render(buf.data(), 2048);
    float peak = 0;
    for (const float s : buf) peak = std::max(peak, std::fabs(s));
    CHECK(peak > 0.01f);
    {
        audio::OneShot streamed;
        streamed.bus = audio::Bus::Music;
        CHECK((*eng)->play_one_shot("audio/music.wav", streamed).ok());
    }
    fs::unmount(game);

    // Re-exporting over a previous export works; exporting into an unrelated folder does not.
    CHECK(player::export_game(o).ok());
    std::filesystem::create_directories(tmp.path / "busy");
    REQUIRE(fs::write_text_atomic(tmp.path / "busy" / "notes.txt", "keep me").ok());
    o.output = tmp.path / "busy";
    CHECK(player::export_game(o).error().code == ErrorCode::AlreadyExists);
    o.output = src / "build";
    CHECK(player::export_game(o).error().code == ErrorCode::InvalidArgument);
}

TEST_CASE("export: progress reports each stage and a cancel before writing leaves the folder untouched (ADR-1629)") {
    CHECK(player::export_stage_label(player::ExportStage::Packing) == "Packing assets");
    TempDir tmp("gamut_export_cancel");
    const fs::Path src = make_project(tmp.path);

    // Cancelled from the start: fails with Cancelled and creates nothing.
    {
        player::ExportProgress prog;
        prog.cancel = true;
        CHECK(prog.cancellable());
        player::ExportOptions o;
        o.project = src;
        o.output = tmp.path / "cancelled";
        o.include_player = false;
        o.progress = &prog;
        auto r = player::export_game(o);
        REQUIRE_FALSE(r.ok());
        CHECK(r.error().code == ErrorCode::Cancelled);
        CHECK_FALSE(std::filesystem::exists(tmp.path / "cancelled"));
    }
    // A previous export is left exactly as it was by a cancelled re-export.
    const fs::Path out = tmp.path / "out";
    {
        player::ExportProgress prog;
        player::ExportOptions o;
        o.project = src;
        o.output = out;
        o.include_player = false;
        o.progress = &prog;
        auto r = player::export_game(o);
        REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
        CHECK(prog.stage.load() == player::ExportStage::Finishing);
        CHECK_FALSE(prog.cancellable());
        CHECK(prog.fraction() >= 0.97f);
        CHECK(prog.fraction() <= 1.0f);
    }
    const auto pack_time = std::filesystem::last_write_time(out / "game" / "game.vpak");
    const std::string manifest = fs::read_text(out / "export.json").value();
    {
        player::ExportProgress prog;
        prog.cancel = true;
        player::ExportOptions o;
        o.project = src;
        o.output = out;
        o.include_player = false;
        o.progress = &prog;
        auto r = player::export_game(o);
        REQUIRE_FALSE(r.ok());
        CHECK(r.error().code == ErrorCode::Cancelled);
    }
    CHECK(std::filesystem::last_write_time(out / "game" / "game.vpak") == pack_time);
    CHECK(fs::read_text(out / "export.json").value() == manifest);

    // Fractions rise through the stages.
    player::ExportProgress p;
    float last = -1.0f;
    for (int st = 0; st < static_cast<int>(player::ExportStage::Count); ++st) {
        p.stage = static_cast<player::ExportStage>(st);
        p.total = 4;
        p.done = 0;
        const float start = p.fraction();
        CHECK(start >= last);
        p.done = 2;
        CHECK(p.fraction() > start);
        p.done = 4;
        last = p.fraction();
        CHECK(last > start);
    }
}

TEST_CASE("export: packs are compressed by default and can be signed (ADR-0154)") {
    TempDir tmp("gamut_export_sign");
    const fs::Path src = make_project(tmp.path);
    player::ExportOptions o;
    o.project = src;
    o.include_player = false;

    o.output = tmp.path / "raw";
    o.compress = false;
    auto raw = player::export_game(o);
    REQUIRE_MESSAGE(raw.ok(), (raw.ok() ? "" : raw.error().message));
    CHECK(raw->compressed_entries == 0);
    CHECK(raw->signer.empty());

    o.output = tmp.path / "zstd";
    o.compress = true;
    auto packed = player::export_game(o);
    REQUIRE(packed.ok());
    CHECK(packed->compressed_entries > 0);
    CHECK(packed->payload_bytes == raw->payload_bytes);
    CHECK(packed->pack_bytes < raw->pack_bytes);
    // Unsigned export: the manifest names no signer and the player accepts the pack as is.
    auto unsigned_opts = player::pack_open_options(tmp.path / "zstd" / "game");
    REQUIRE(unsigned_opts.ok());
    CHECK(unsigned_opts->trusted_keys.empty());

    const fs::Path key_file = tmp.path / "keys" / "game.key";
    std::filesystem::create_directories(key_file.parent_path());
    auto key = pack::generate_signing_key();
    REQUIRE(key.ok());
    REQUIRE(pack::save_signing_key(*key, key_file).ok());
    o.output = tmp.path / "signed";
    o.signing_key = key_file;
    auto sg = player::export_game(o);
    REQUIRE_MESSAGE(sg.ok(), (sg.ok() ? "" : sg.error().message));
    CHECK(sg->signer == pack::to_hex(key->public_key()));
    auto manifest = json::parse(fs::read_text(tmp.path / "signed" / "export.json").value());
    REQUIRE(manifest.ok());
    CHECK((*manifest)["signing_public_key"].as_string() == sg->signer);
    CHECK((*manifest)["pack_version"].as_number() == 2);
    const auto& files = (*manifest)["files"];
    REQUIRE(files.size() == sg->files);
    CHECK(files[std::size_t{0}]["blake2b256"].as_string().size() == 64);

    // The player's policy: the manifest's key is required...
    const fs::Path game = tmp.path / "signed" / "game";
    auto po = player::pack_open_options(game);
    REQUIRE(po.ok());
    REQUIRE(po->trusted_keys.size() == 1);
    CHECK(po->trusted_keys[0] == key->public_key());
    auto opened = pack::Pack::open(game / "game.vpak", *po);
    REQUIRE(opened.ok());
    for (const auto& e : (*opened)->entries()) CHECK((*opened)->read(e.path).ok());
    // ...so swapping in an unsigned pack (or one signed by someone else) is refused.
    std::filesystem::copy_file(tmp.path / "zstd" / "game" / "game.vpak", game / "game.vpak",
                               std::filesystem::copy_options::overwrite_existing);
    CHECK_FALSE(pack::Pack::open(game / "game.vpak", *po).ok());
    // An explicit key wins over the manifest; a malformed one is an error.
    auto other = pack::generate_signing_key();
    REQUIRE(other.ok());
    auto explicit_opts = player::pack_open_options(game, pack::to_hex(other->public_key()));
    REQUIRE(explicit_opts.ok());
    CHECK(explicit_opts->trusted_keys[0] == other->public_key());
    CHECK_FALSE(player::pack_open_options(game, "zz").ok());
    // A missing key file fails the export instead of shipping an unsigned pack.
    o.output = tmp.path / "nokey";
    o.signing_key = tmp.path / "keys" / "missing.key";
    CHECK_FALSE(player::export_game(o).ok());
}

TEST_CASE("export: patches and DLC layer over a shipped game.vpak (ADR-2451)") {
    TempDir tmp("gamut_export_layers");
    const fs::Path src = make_project(tmp.path);
    const fs::Path key_file = tmp.path / "game.key";
    auto key = pack::generate_signing_key();
    REQUIRE(key.ok());
    REQUIRE(pack::save_signing_key(*key, key_file).ok());
    player::ExportOptions o;
    o.project = src;
    o.include_player = false;
    o.signing_key = key_file;
    o.output = tmp.path / "v1";
    REQUIRE(player::export_game(o).ok());
    // Version 2 renames the game; the "DLC" build adds a texture and changes nothing else.
    auto text = fs::read_text(src / "gamut.project");
    REQUIRE(text.ok());
    std::string v2 = *text;
    const auto at = v2.find("Export Test!");
    REQUIRE(at != std::string::npos);
    v2.replace(at, 12, "Export Test 2");
    REQUIRE(fs::write_text_atomic(src / "gamut.project", v2).ok());
    o.output = tmp.path / "v2";
    REQUIRE(player::export_game(o).ok());
    REQUIRE(fs::write_text_atomic(src / "gamut.project", *text).ok());
    auto png = render::encode_png(render::make_checker(16, 2, 0xff00ffffu, 0xff000000u));
    REQUIRE(png.ok());
    write_bytes(src / "assets" / "textures" / "dlc_banner.png", *png);
    o.output = tmp.path / "dlc_build";
    REQUIRE(player::export_game(o).ok());

    const fs::Path game = tmp.path / "v1" / "game";
    auto po = player::pack_open_options(game);
    REQUIRE(po.ok());
    auto base = pack::Pack::open(game / "game.vpak", *po);
    REQUIRE(base.ok());
    auto v2pack = pack::Pack::open(tmp.path / "v2" / "game" / "game.vpak", *po);
    auto dlcpack = pack::Pack::open(tmp.path / "dlc_build" / "game" / "game.vpak", *po);
    REQUIRE(v2pack.ok());
    REQUIRE(dlcpack.ok());
    pack::WriteOptions wo;
    wo.signing_key = &*key;
    std::filesystem::create_directories(game / "patches");
    std::filesystem::create_directories(game / "dlc");
    auto patch = player::write_game_layer(**base, **v2pack, pack::LayerKind::Patch, "1.0.1", game / "patches" / "001.vpak", wo);
    REQUIRE_MESSAGE(patch.ok(), (patch.ok() ? "" : patch.error().message));
    CHECK(patch->changed >= 1);
    CHECK(patch->unchanged > patch->changed); // the patch is much smaller than the game
    auto dlc = player::write_game_layer(**base, **dlcpack, pack::LayerKind::Dlc, "Banner", game / "dlc" / "banner.vpak", wo);
    REQUIRE_MESSAGE(dlc.ok(), (dlc.ok() ? "" : dlc.error().message));
    CHECK(dlc->added >= 1);
    // A patch for another build of the game (v2 -> v1) is skipped, not applied.
    REQUIRE(pack::write_layer(**v2pack, **base, pack::LayerKind::Patch, "stale", game / "patches" / "000_stale.vpak", wo).ok());

    fs::mount(game, *base);
    auto layers = player::mount_game_layers(game, **base, *po);
    REQUIRE_MESSAGE(layers.ok(), (layers.ok() ? "" : layers.error().message));
    REQUIRE(layers->size() == 3);
    CHECK((*layers)[0].info.name == "Banner");
    CHECK((*layers)[1].skipped);
    CHECK_FALSE((*layers)[2].skipped);
    auto proj = project::Project::open(game);
    REQUIRE_MESSAGE(proj.ok(), (proj.ok() ? "" : proj.error().message));
    CHECK(proj->settings().name == "Export Test 2");
    // The DLC's asset records reach the packaged asset database next to the game's.
    auto db = assets::AssetDatabase::open_packaged(game);
    REQUIRE_MESSAGE(db.ok(), (db.ok() ? "" : db.error().message));
    const auto* banner = (*db)->find_path("textures/dlc_banner.png");
    REQUIRE(banner != nullptr);
    CHECK(fs::exists((*db)->cooked_path(banner->uuid))); // its cooked texture comes from the DLC pack
    CHECK((*db)->find_path("textures/logo.png") != nullptr);
    fs::unmount(game);

    // ADR-2516: a patch made on top of 1.0.1 mounts after it even though its file sorts first;
    // one made on top of a patch players do not have is skipped.
    {
        pack::PackWriter w3;
        for (const pack::EntryInfo& e : (*v2pack)->entries()) {
            auto bytes = (*v2pack)->read(e.path);
            REQUIRE(bytes.ok());
            REQUIRE(w3.add(e.path, *bytes));
        }
        REQUIRE(w3.add_text("chain.txt", "after 1.0.1"));
        REQUIRE(w3.write(tmp.path / "v3.vpak", wo));
        auto v3 = pack::Pack::open(tmp.path / "v3.vpak", *po);
        REQUIRE(v3.ok());
        auto p1 = pack::Pack::open(game / "patches" / "001.vpak", *po);
        REQUIRE(p1.ok());
        auto chained = player::write_game_layer(**base, **v3, pack::LayerKind::Patch, "1.0.2", game / "patches" / "000_next.vpak", wo, p1->get());
        REQUIRE_MESSAGE(chained.ok(), (chained.ok() ? "" : chained.error().message));
        CHECK(chained->added == 1);
        REQUIRE(player::write_game_layer(**base, **dlcpack, pack::LayerKind::Patch, "loose", tmp.path / "loose.vpak", wo).ok());
        auto loose = pack::Pack::open(tmp.path / "loose.vpak", *po);
        REQUIRE(loose.ok());
        REQUIRE(player::write_game_layer(**base, **v3, pack::LayerKind::Patch, "orphan", game / "patches" / "004_orphan.vpak", wo, loose->get()).ok());

        fs::mount(game, *base);
        auto chain = player::mount_game_layers(game, **base, *po);
        REQUIRE_MESSAGE(chain.ok(), (chain.ok() ? "" : chain.error().message));
        REQUIRE(chain->size() == 5);
        CHECK((*chain)[0].info.name == "Banner");
        CHECK((*chain)[1].skipped); // the stale patch
        CHECK((*chain)[2].info.name == "1.0.1");
        CHECK((*chain)[3].info.name == "1.0.2");
        CHECK_FALSE((*chain)[3].skipped);
        CHECK((*chain)[4].info.name == "orphan");
        CHECK((*chain)[4].skipped);
        CHECK(fs::read_text(game / "chain.txt").value() == "after 1.0.1");
        auto proj2 = project::Project::open(game);
        REQUIRE(proj2.ok());
        CHECK(proj2->settings().name == "Export Test 2");
        fs::unmount(game);
        std::filesystem::remove(game / "patches" / "000_next.vpak");
        std::filesystem::remove(game / "patches" / "004_orphan.vpak");
    }

    // A signed game refuses unsigned layers; a plain pack in patches/ is an error.
    REQUIRE(pack::write_layer(**base, **v2pack, pack::LayerKind::Patch, "unsigned", game / "patches" / "002.vpak").ok());
    fs::mount(game, *base);
    CHECK_FALSE(player::mount_game_layers(game, **base, *po).ok());
    fs::unmount(game);
    std::filesystem::remove(game / "patches" / "002.vpak");
    std::filesystem::copy_file(game / "game.vpak", game / "patches" / "003.vpak");
    fs::mount(game, *base);
    auto plain = player::mount_game_layers(game, **base, *po);
    REQUIRE_FALSE(plain.ok());
    CHECK(plain.error().message.find("not a patch or DLC") != std::string::npos);
}

TEST_CASE("export: over the texture budget an export fails and names the largest assets (ADR-1648, ADR-2499)") {
    TempDir tmp("gamut_export_texture_budget");
    const fs::Path src = make_project(tmp.path);
    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "out";
    o.include_player = false;
    const auto has_budget_warning = [](const player::ExportReport& r) {
        return std::any_of(r.warnings.begin(), r.warnings.end(),
                           [](const std::string& w) { return w.find("texture budget") != std::string::npos; });
    };
    auto none = player::export_game(o); // no budget: no warning, nothing in export.json
    REQUIRE_MESSAGE(none.ok(), (none.ok() ? "" : none.error().message));
    CHECK(none->texture_budget_bytes == 0);
    CHECK_FALSE(none->over_texture_budget);
    CHECK_FALSE(has_budget_warning(*none));
    CHECK((*json::parse(fs::read_text(o.output / "export.json").value())).find("texture_budget_bytes") == nullptr);
    const std::uint64_t shipped = none->cooked_bytes_out;
    REQUIRE(shipped > 0);

    auto set_budget = [&](double mb) {
        auto p = project::Project::open(src);
        REQUIRE(p.ok());
        p->settings().texture_budget_mb = mb;
        REQUIRE(p->save().ok());
    };
    set_budget(static_cast<double>(shipped) / 2e6); // half of what ships
    auto refused = player::export_game(o); // the default: over budget is an error
    REQUIRE_FALSE(refused.ok());
    CHECK(refused.error().message.find("texture budget") != std::string::npos);
    CHECK(refused.error().message.find("largest: ") != std::string::npos);
    CHECK(refused.error().message.find("--allow-over-budget") != std::string::npos);
    o.allow_over_texture_budget = true; // allowed for this export: a warning
    auto over = player::export_game(o);
    o.allow_over_texture_budget = false;
    REQUIRE_MESSAGE(over.ok(), (over.ok() ? "" : over.error().message));
    CHECK(static_cast<double>(over->texture_budget_bytes) == doctest::Approx(static_cast<double>(shipped) / 2.0).epsilon(0.001));
    CHECK(over->over_texture_budget);
    REQUIRE(has_budget_warning(*over));
    const std::string w = *std::find_if(over->warnings.begin(), over->warnings.end(),
                                        [](const std::string& s) { return s.find("texture budget") != std::string::npos; });
    CHECK(w.find("rendering.texture_budget_mb") != std::string::npos);
    CHECK(w.find("largest: ") != std::string::npos);
    CHECK(w.find(" MB)") != std::string::npos);
    auto manifest = json::parse(fs::read_text(o.output / "export.json").value());
    REQUIRE(manifest.ok());
    CHECK((*manifest)["over_texture_budget"].as_bool());
    CHECK((*manifest)["texture_budget_bytes"].as_number() == doctest::Approx(static_cast<double>(over->texture_budget_bytes)));

    set_budget(static_cast<double>(shipped) * 2.0 / 1e6); // room to spare
    auto under = player::export_game(o);
    REQUIRE(under.ok());
    CHECK_FALSE(under->over_texture_budget);
    CHECK_FALSE(has_budget_warning(*under));
    CHECK_FALSE((*json::parse(fs::read_text(o.output / "export.json").value()))["over_texture_budget"].as_bool(true));
}

TEST_CASE("export: the default target ships desktop textures with the desktop player") {
    CHECK(player::resolve_export_target("auto", true) == "desktop");
    CHECK(player::resolve_export_target("", true) == "desktop");
    CHECK(player::resolve_export_target("auto", false) == "all");
    CHECK(player::resolve_export_target("web", true) == "web");
    CHECK(player::resolve_export_target("all", true) == "all");
    CHECK(player::ExportOptions{}.target == "auto");
}

TEST_CASE("export: the web target writes index.html, the web player and game/game.vpak (ADR-0902)") {
    TempDir tmp("gamut_export_web");
    const fs::Path src = make_project(tmp.path);
    // A stand-in web player: the exporter only copies the three files.
    const fs::Path web = tmp.path / "webplayer";
    std::filesystem::create_directories(web);
    REQUIRE(fs::write_text_atomic(web / "gamut_web.html", "<html><head><title>Gamut game</title></head></html>").ok());
    REQUIRE(fs::write_text_atomic(web / "gamut_web.js", "// js").ok());
    REQUIRE(fs::write_text_atomic(web / "gamut_web.wasm", "wasm").ok());

    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "out";
    o.target = "web";
    o.player_executable = tmp.path / "missing";
    CHECK(player::export_game(o).error().code == ErrorCode::NotFound); // no web player there
    o.bundle = "appimage";
    o.player_executable = web;
    CHECK(player::export_game(o).error().code == ErrorCode::InvalidArgument);
    o.bundle = "auto";
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    CHECK(r->target == "web");
    CHECK(r->executable == o.output / "index.html");
    CHECK(r->pack == o.output / "game" / "game.vpak");
    CHECK(std::filesystem::is_regular_file(o.output / "gamut_web.js"));
    CHECK(std::filesystem::is_regular_file(o.output / "gamut_web.wasm"));
    const std::string page = fs::read_text(o.output / "index.html").value();
    CHECK(page.find("<title>Gamut game</title>") == std::string::npos); // replaced by the project name
    CHECK(page.find("<title>") != std::string::npos);
    auto manifest = json::parse(fs::read_text(o.output / "export.json").value());
    REQUIRE(manifest.ok());
    CHECK((*manifest)["target"].as_string() == "web");
    CHECK(pack::Pack::open(r->pack).ok());
    // Exporting again into the same folder is allowed (a previous export).
    CHECK(player::export_game(o).ok());
}

TEST_CASE("export: the desktop target ships BC7-only textures that still load and decode") {
    TempDir tmp("gamut_export_desktop_bc7");
    const fs::Path src = make_project(tmp.path);
    {
        auto db = assets::AssetDatabase::open(src);
        REQUIRE(db.ok());
        const auto* logo = (*db)->find_path("textures/logo.png");
        REQUIRE(logo);
        json::Value settings = logo->settings.is_object() ? logo->settings : json::Value::object();
        settings.set("compression", "bc7+astc4x4");
        REQUIRE((*db)->set_settings(logo->uuid, settings).ok());
    }
    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "out";
    o.include_player = false;
    o.target = "mars";
    CHECK(player::export_game(o).error().code == ErrorCode::InvalidArgument);
    o.target = "desktop";
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    CHECK(r->target == "desktop");
    CHECK(r->cooked_bytes_out < r->cooked_bytes_in);
    auto manifest = json::parse(fs::read_text(tmp.path / "out" / "export.json").value());
    REQUIRE(manifest.ok());
    CHECK((*manifest)["target"].as_string() == "desktop");

    const fs::Path game = tmp.path / "shipped" / "game";
    std::filesystem::create_directories(game);
    std::filesystem::copy_file(r->pack, game / "game.vpak");
    auto shipped = pack::Pack::open(game / "game.vpak");
    REQUIRE(shipped.ok());
    fs::mount(game, *shipped);
    auto db = assets::AssetDatabase::open_packaged(game);
    REQUIRE(db.ok());
    const auto* logo = (*db)->find_path("textures/logo.png");
    REQUIRE(logo);
    auto tex = (*db)->load_texture(logo->uuid);
    REQUIRE(tex.ok());
    REQUIRE(tex->compressed.size() == 1);
    CHECK(tex->compressed[0].codec == assets::TextureCodec::BC7);
    CHECK(tex->mips[0].width == 32);
    CHECK(tex->mips[0].pixels.empty() == false); // 32 px is under the 64 px RGBA8 floor
    auto m = (*db)->find_path("models/quad.gltf");
    REQUIRE(m);
    CHECK((*db)->load_model(m->uuid).ok());
    fs::unmount(game);
}

TEST_CASE("export: the no-code templates ship with every behaviour and asset they use") {
    TempDir tmp("gamut_export_nocode");
    project::register_components();
    for (const char* id : {"nocode", "nocode3d"}) {
        CAPTURE(id);
        const fs::Path src = tmp.path / id / "src";
        REQUIRE(project::Project::create(src, "No Code", id).ok());
        player::ExportOptions o;
        o.project = src;
        o.output = tmp.path / id / "out";
        o.include_player = false;
        auto r = player::export_game(o);
        REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
        const fs::Path game = tmp.path / id / "shipped";
        std::filesystem::create_directories(game);
        std::filesystem::copy_file(r->pack, game / "game.vpak");
        auto pk = pack::Pack::open(game / "game.vpak");
        REQUIRE(pk.ok());
        fs::mount(game, *pk);
        auto proj = project::Project::open(game);
        REQUIRE(proj.ok());
        auto db = assets::AssetDatabase::open_packaged(game);
        REQUIRE(db.ok());
        auto path = proj->startup_scene_path();
        REQUIRE(path.ok());
        scene::Scene scene;
        REQUIRE(scene.load_file(*path).ok());
        // The level is all there, as behaviours rather than scripts.
        auto& w = scene.world();
        const scene::Entity player = scene.find_by_name("Player");
        REQUIRE_FALSE(player.is_null());
        CHECK(w.get<script::HealthComponent>(player));
        CHECK((w.get<script::PlatformerMovementComponent>(player) || w.get<script::TopDownMovementComponent>(player)));
        const scene::Entity rules = scene.find_by_name("Game Rules");
        REQUIRE_FALSE(rules.is_null());
        CHECK(w.get<script::GameRulesComponent>(rules));
        std::size_t coins = 0, goals = 0, patrols = 0, scripts = 0;
        std::vector<scene::Entity> all = scene.roots();
        for (std::size_t i = 0; i < all.size(); ++i)
            for (const scene::Entity c : scene.children(all[i])) all.push_back(c);
        CHECK(all.size() > 20);
        for (const scene::Entity e : all) {
            coins += w.get<script::CollectibleComponent>(e) ? 1 : 0;
            goals += w.get<script::GoalComponent>(e) ? 1 : 0;
            patrols += w.get<script::PatrolComponent>(e) ? 1 : 0;
            scripts += w.get<script::ScriptComponent>(e) ? 1 : 0;
            // Every material and model the level points at was packed.
            if (const auto* m = w.get<scene::MeshRendererComponent>(e); m && !m->material_asset.is_nil())
                CHECK((*db)->find(m->material_asset));
        }
        CHECK(coins >= 5);
        CHECK(goals == 1);
        CHECK(patrols >= 1);
        CHECK(scripts == 0);
        if (std::string_view(id) == "nocode3d") {
            CHECK((*pk)->contains("assets/shaders/lava.vshader"));
            CHECK((*pk)->contains("assets/materials/lava.vmat"));
        }
        fs::unmount(game);
    }
}

TEST_CASE("export: broken scripts and missing references fail the export") {
    TempDir tmp("gamut_export_bad");
    const fs::Path src = make_project(tmp.path);
    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "out";
    o.include_player = false;

    REQUIRE(fs::write_text_atomic(src / "assets" / "scripts" / "broken.luau", "local M = {}\nfunction M:update(dt\nreturn M\n").ok());
    auto r = player::export_game(o);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("broken.luau") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(o.output / "game" / "game.vpak"));
    std::filesystem::remove(src / "assets" / "scripts" / "broken.luau");
    std::filesystem::remove(src / "assets" / "scripts" / "broken.luau.meta");

    // A scene entity referencing a script that does not exist.
    std::filesystem::remove(src / "assets" / "scripts" / "coin.luau");
    std::filesystem::remove(src / "assets" / "scripts" / "coin.luau.meta");
    r = player::export_game(o);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("missing script 'scripts/coin.luau'") != std::string::npos);

    // A missing player executable is reported when the player is requested.
    REQUIRE(fs::write_text_atomic(src / "assets" / "scripts" / "coin.luau", "local M = {}\nreturn M\n").ok());
    o.include_player = true;
    o.player_executable = tmp.path / "no_such_player";
    r = player::export_game(o);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().code == ErrorCode::NotFound);
}

TEST_CASE("export: materials ship verbatim and broken material references fail the export") {
    TempDir tmp("gamut_export_mat");
    const fs::Path src = make_project(tmp.path);
    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "out";
    o.include_player = false;
    auto db = assets::AssetDatabase::open(src);
    REQUIRE(db.ok());
    const Uuid logo = (*db)->find_path("textures/logo.png")->uuid;

    assets::MaterialAsset m;
    m.base_color_texture = logo;
    m.uv_scale = {2, 2};
    REQUIRE(assets::save_material_file(src / "assets" / "materials" / "tiles.vmat", m).ok());
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    {
        // Materials are used from source: the file ships as-is.
        auto pack = pack::Pack::open(r->pack);
        REQUIRE(pack.ok());
        CHECK((*pack)->contains("assets/materials/tiles.vmat"));
    }

    // A material pointing at a texture that does not exist.
    m.normal_texture = Uuid::generate();
    REQUIRE(assets::save_material_file(src / "assets" / "materials" / "tiles.vmat", m).ok());
    std::filesystem::remove_all(o.output);
    r = player::export_game(o);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("Normal texture") != std::string::npos);

    // A malformed material file.
    REQUIRE(fs::write_text_atomic(src / "assets" / "materials" / "tiles.vmat", "{\"gamut_material\": 1, \"metallic\": \"x\"}").ok());
    r = player::export_game(o);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("metallic") != std::string::npos);
}

TEST_CASE("export: the scene's baked lightmap ships with it; a missing bake is a warning") {
    TempDir tmp("gamut_export_lightmap");
    const fs::Path src = make_project(tmp.path);
    project::register_components();
    scene::Scene s;
    REQUIRE(s.load_file(src / "scenes" / "main.vscene").ok());
    const scene::Entity env = s.create("Baked Environment");
    s.world().add<gameplay::EnvironmentComponent>(env).lightmap = "scenes/main.vlightmap";
    REQUIRE(s.save_file(src / "scenes" / "main.vscene").ok());

    player::ExportOptions o;
    o.project = src;
    o.include_player = false;

    // Not baked yet: the game still exports (realtime lighting) and says why it looks different.
    o.output = tmp.path / "out_missing";
    auto missing = player::export_game(o);
    REQUIRE_MESSAGE(missing.ok(), (missing.ok() ? "" : missing.error().message));
    bool warned = false;
    for (const auto& w : missing->warnings) warned = warned || w.find("main.vlightmap") != std::string::npos;
    CHECK(warned);

    write_bytes(src / "scenes" / "main.vlightmap", {1, 2, 3, 4});
    o.output = tmp.path / "out";
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    auto pk = pack::Pack::open(r->pack);
    REQUIRE(pk.ok());
    CHECK((*pk)->contains("scenes/main.vlightmap"));
}

TEST_CASE("export: window.icon round-trips and ships verbatim in the pack (ADR-0433)") {
    // The built-in Gamut icon decodes.
    auto def = render::decode_image(player::default_icon_png());
    REQUIRE(def.ok());
    CHECK(def->width == 192);
    CHECK(def->height == 192);

    TempDir tmp("gamut_export_icon");
    const fs::Path src = make_project(tmp.path);
    {
        auto p = project::Project::open(src);
        REQUIRE(p.ok());
        CHECK(p->settings().window_icon.empty());
        p->settings().window_icon = "assets/textures/logo.png";
        REQUIRE(p->save().ok());
    }
    auto p = project::Project::open(src);
    REQUIRE(p.ok());
    CHECK(p->settings().window_icon == "assets/textures/logo.png");

    player::ExportOptions o;
    o.project = src;
    o.include_player = false;
    o.output = tmp.path / "out";
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    auto pk = pack::Pack::open(r->pack);
    REQUIRE(pk.ok());
    auto icon = (*pk)->read(player::kPackedWindowIcon);
    REQUIRE(icon.ok());
    CHECK(*icon == fs::read_binary(src / "assets" / "textures" / "logo.png").value());
    auto decoded = render::decode_image(*icon);
    REQUIRE(decoded.ok());
    CHECK(decoded->width == 32);

    // A missing icon fails the export instead of shipping a game with the wrong icon.
    p->settings().window_icon = "assets/textures/missing.png";
    REQUIRE(p->save().ok());
    o.output = tmp.path / "out2";
    CHECK_FALSE(player::export_game(o).ok());
}

TEST_CASE("export: textures of linear 3D materials are block-compressed at export and cached (ADR-0435)") {
    TempDir tmp("gamut_export_texcomp");
    const fs::Path src = make_project(tmp.path);
    auto big = render::encode_png(render::make_checker(128, 8, 0xff2040c0u, 0xffc0a020u));
    REQUIRE(big.ok());
    write_bytes(src / "assets" / "textures" / "wall.png", *big);  // used by a linear material
    write_bytes(src / "assets" / "textures" / "pixel.png", *big); // used by a nearest material
    write_bytes(src / "assets" / "textures" / "sprite.png", *big); // used by no material
    auto db = assets::AssetDatabase::open(src);
    REQUIRE(db.ok());
    REQUIRE((*db)->import_all().failed == 0);
    const auto uuid = [&](const char* p) { return (*db)->find_path(p)->uuid; };
    assets::MaterialAsset wall;
    wall.base_color_texture = uuid("textures/wall.png");
    REQUIRE(assets::save_material_file(src / "assets" / "materials" / "wall.vmat", wall).ok());
    assets::MaterialAsset pixel;
    pixel.base_color_texture = uuid("textures/pixel.png");
    pixel.filter = assets::TextureFilter::Nearest;
    REQUIRE(assets::save_material_file(src / "assets" / "materials" / "pixel.vmat", pixel).ok());

    player::ExportOptions o;
    o.project = src;
    o.include_player = false;
    o.target = "desktop";
    o.output = tmp.path / "out";
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    CHECK(r->textures_compressed == 1);
    auto pk = pack::Pack::open(r->pack);
    REQUIRE(pk.ok());
    const auto shipped = [&](const char* p) {
        auto bytes = (*pk)->read(std::format(".gamut/cache/{}.vcooked", uuid(p).to_string()));
        REQUIRE(bytes.ok());
        auto t = assets::deserialize_texture(*bytes);
        REQUIRE(t.ok());
        return std::move(*t);
    };
    const assets::CookedTexture w = shipped("textures/wall.png");
    REQUIRE(w.compressed.size() == 1);
    CHECK(w.compressed[0].codec == assets::TextureCodec::BC7);
    CHECK(w.mips[0].pixels.empty()); // above 64 px the level ships BC7 only
    auto level0 = assets::rgba8_level(w, 0); // still decodable for CPU users and GLES
    REQUIRE(level0.ok());
    CHECK(level0->width == 128);
    CHECK(shipped("textures/pixel.png").compressed.empty());
    CHECK(shipped("textures/sprite.png").compressed.empty());

    // A second export reuses the encoded texture.
    o.output = tmp.path / "out2";
    auto again = player::export_game(o);
    REQUIRE(again.ok());
    CHECK(again->textures_compressed == 1);
    CHECK(std::filesystem::exists(src / ".gamut" / "export_cache"));
    // Opting out ships the cooked cache's form.
    o.output = tmp.path / "out3";
    o.compress_textures = false;
    auto plain = player::export_game(o);
    REQUIRE(plain.ok());
    CHECK(plain->textures_compressed == 0);
}

TEST_CASE("export: the Studio texture preview and the export ship the same bytes from one cache (ADR-0501)") {
    TempDir tmp("gamut_export_preview");
    const fs::Path src = make_project(tmp.path);
    auto big = render::encode_png(render::make_checker(128, 8, 0xff2040c0u, 0xffc0a020u));
    REQUIRE(big.ok());
    write_bytes(src / "assets" / "textures" / "wall.png", *big);
    write_bytes(src / "assets" / "textures" / "sprite.png", *big);
    auto db = assets::AssetDatabase::open(src);
    REQUIRE(db.ok());
    REQUIRE((*db)->import_all().failed == 0);
    const Uuid wall_id = (*db)->find_path("textures/wall.png")->uuid;
    const Uuid sprite_id = (*db)->find_path("textures/sprite.png")->uuid;
    assets::MaterialAsset wall;
    wall.base_color_texture = wall_id;
    REQUIRE(assets::save_material_file(src / "assets" / "materials" / "wall.vmat", wall).ok());
    (void)(*db)->refresh();

    // Preview first, as Studio does with rendering.preview_textures = "desktop".
    auto shipped = assets::ShippedTextures::create(**db, "desktop");
    REQUIRE(shipped.ok());
    (*db)->set_shipped_preview(*shipped);
    auto previewed = (*db)->load_texture(wall_id);
    REQUIRE(previewed.ok());
    REQUIRE(previewed->compressed.size() == 1);
    CHECK(previewed->compressed[0].codec == assets::TextureCodec::BC7);
    CHECK(previewed->mips[0].pixels.empty()); // exactly the shipped layout
    auto sprite = (*db)->load_texture(sprite_id);
    REQUIRE(sprite.ok());
    CHECK(sprite->compressed.empty());
    CHECK((*shipped)->stats().encoded == 1);
    const auto preview_file = (*shipped)->shipped_path(*(*db)->find(wall_id), (*db)->cooked_path(wall_id));
    REQUIRE(preview_file.ok());
    CHECK(preview_file->parent_path().filename() == "export_cache");
    auto preview_bytes = fs::read_binary(*preview_file);
    REQUIRE(preview_bytes.ok());
    // A cooked file that the profile leaves alone is read in place.
    const auto sprite_file = (*shipped)->shipped_path(*(*db)->find(sprite_id), (*db)->cooked_path(sprite_id));
    REQUIRE(sprite_file.ok());
    CHECK(*sprite_file == (*db)->cooked_path(sprite_id));
    db->reset();

    // The export reuses the preview's encode and ships the same bytes.
    player::ExportOptions o;
    o.project = src;
    o.include_player = false;
    o.target = "desktop";
    o.output = tmp.path / "out";
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    CHECK(r->textures_compressed == 1);
    auto pk = pack::Pack::open(r->pack);
    REQUIRE(pk.ok());
    auto in_pack = (*pk)->read(std::format(".gamut/cache/{}.vcooked", wall_id.to_string()));
    REQUIRE(in_pack.ok());
    CHECK(*in_pack == *preview_bytes);
}

TEST_CASE("export: a cooked file whose time alone moved keeps its texture preview answer (ADR-2675)") {
    TempDir tmp("gamut_preview_touch");
    const fs::Path src = make_project(tmp.path);
    auto big = render::encode_png(render::make_checker(128, 8, 0xff2040c0u, 0xffc0a020u));
    REQUIRE(big.ok());
    write_bytes(src / "assets" / "textures" / "wall.png", *big);
    auto db = assets::AssetDatabase::open(src);
    REQUIRE(db.ok());
    REQUIRE((*db)->import_all().failed == 0);
    const Uuid wall_id = (*db)->find_path("textures/wall.png")->uuid;
    assets::MaterialAsset wall;
    wall.base_color_texture = wall_id;
    REQUIRE(assets::save_material_file(src / "assets" / "materials" / "wall.vmat", wall).ok());
    (void)(*db)->refresh();
    auto shipped = assets::ShippedTextures::create(**db, "desktop");
    REQUIRE(shipped.ok());
    const fs::Path cooked = (*db)->cooked_path(wall_id);
    const auto first = (*shipped)->shipped_path(*(*db)->find(wall_id), cooked);
    REQUIRE(first.ok());
    CHECK(first->parent_path().filename() == "export_cache");
    REQUIRE((*shipped)->stats().assets == 1);
    REQUIRE((*shipped)->stats().encoded == 1);

    // A shared-cache hit in another project touches the entry this cooked file is hard-linked to
    // (ADR-0180): only its time changes. The memo must not resolve (and hash) the file again.
    std::error_code ec;
    std::filesystem::last_write_time(cooked, std::filesystem::last_write_time(cooked, ec) + std::chrono::seconds(5), ec);
    REQUIRE_FALSE(ec);
    for (int i = 0; i < 3; ++i) {
        const auto again = (*shipped)->shipped_path(*(*db)->find(wall_id), cooked);
        REQUIRE(again.ok());
        CHECK(*again == *first);
    }
    CHECK((*shipped)->stats().assets == 1);
    CHECK((*shipped)->stats().encoded == 1);

    // Real new content is still resolved again: a different source re-cooks with a new key.
    auto other = render::encode_png(render::make_checker(128, 16, 0xff10a010u, 0xff2020f0u));
    REQUIRE(other.ok());
    write_bytes(src / "assets" / "textures" / "wall.png", *other);
    auto reimported = (*db)->import(wall_id);
    REQUIRE(reimported.ok());
    REQUIRE(*reimported);
    const auto fresh = (*shipped)->shipped_path(*(*db)->find(wall_id), cooked);
    REQUIRE(fresh.ok());
    CHECK((*shipped)->stats().assets == 2);
    CHECK((*shipped)->stats().encoded == 2);
    CHECK(*fresh != *first);

    // A damaged cooked file of the same size is never matched by its (unparsable) header.
    auto bytes = fs::read_binary(cooked);
    REQUIRE(bytes.ok());
    std::fill(bytes->begin(), bytes->begin() + std::min<std::size_t>(bytes->size(), 16), std::uint8_t{0});
    write_bytes(cooked, *bytes);
    std::filesystem::last_write_time(cooked, std::filesystem::last_write_time(cooked, ec) + std::chrono::seconds(10), ec);
    const auto damaged = (*shipped)->shipped_path(*(*db)->find(wall_id), cooked);
    CHECK((!damaged.ok() || (*shipped)->stats().assets == 3)); // resolved again or refused, never memoised
}

TEST_CASE("project: rendering.preview_textures round-trips and rejects unknown targets (ADR-0501)") {
    TempDir tmp("gamut_preview_setting");
    const fs::Path src = make_project(tmp.path);
    auto p = project::Project::open(src);
    REQUIRE(p.ok());
    CHECK(p->settings().preview_textures == "off");
    p->settings().preview_textures = "desktop";
    REQUIRE(p->save().ok());
    auto again = project::Project::open(src);
    REQUIRE(again.ok());
    CHECK(again->settings().preview_textures == "desktop");
    auto text = fs::read_text(src / "gamut.project");
    REQUIRE(text.ok());
    const auto at = text->find("\"desktop\"");
    REQUIRE(at != std::string::npos);
    std::string bad = *text;
    bad.replace(at, 9, "\"phone\"");
    write_bytes(src / "gamut.project", std::vector<std::uint8_t>(bad.begin(), bad.end()));
    auto rejected = project::Project::open(src);
    REQUIRE_FALSE(rejected.ok());
    CHECK(rejected.error().message.find("preview_textures") != std::string::npos);
}

TEST_CASE("video: ffmpeg arguments follow the container (ADR-0436)") {
    using gamut::player::video_encode_args;
    const auto has = [](const std::vector<std::string>& a, std::string_view s) { return std::ranges::find(a, s) != a.end(); };
    const auto mp4 = video_encode_args("ffmpeg", "out/clip.MP4", 641, 360, 30);
    CHECK(mp4.front() == "ffmpeg");
    CHECK(mp4.back() == "out/clip.MP4");
    CHECK(has(mp4, "641x360"));
    CHECK(has(mp4, "30"));
    CHECK(has(mp4, "yuv420p"));
    CHECK(has(mp4, "+faststart"));
    CHECK(has(mp4, "pad=ceil(iw/2)*2:ceil(ih/2)*2")); // odd widths are padded, not rejected
    const auto webm = video_encode_args("ffmpeg", "clip.webm", 64, 64, 60);
    CHECK(has(webm, "32"));
    CHECK_FALSE(has(webm, "+faststart"));
    const auto gif = video_encode_args("ffmpeg", "clip.gif", 64, 64, 15);
    CHECK_FALSE(has(gif, "yuv420p"));
    CHECK(std::ranges::any_of(gif, [](const std::string& s) { return s.find("palettegen") != std::string::npos; }));
}

TEST_CASE("video: a recording needs a frame count and a frame rate dividing 60 (ADR-0436)") {
    gamut::player::PlayerOptions o;
    o.project = "does-not-matter";
    o.video = "clip.mp4";
    auto r = gamut::player::run(o);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().code == gamut::ErrorCode::InvalidArgument);
    o.max_frames = 10;
    o.video_fps = 7;
    r = gamut::player::run(o);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("divide 60") != std::string::npos);
}

TEST_CASE("export: --bundle app writes a macOS application bundle the player finds its game in (ADR-0437)") {
    TempDir tmp("gamut_export_app");
    const fs::Path src = make_project(tmp.path);
    REQUIRE(fs::write_text_atomic(src / "CREDITS.md", "# Asset credits\n").ok());
    const fs::Path fake_player = tmp.path / "fake_player";
    REQUIRE(fs::write_text_atomic(fake_player, "#!/bin/sh\n").ok());
    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "out";
    o.player_executable = fake_player;
    o.executable_name = "Space Game";
    o.bundle = "app";
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    const fs::Path app = tmp.path / "out" / "Space_Game.app";
    CHECK(r->bundle == app);
    CHECK(r->executable == app / "Contents" / "MacOS" / "Space_Game");
    CHECK(std::filesystem::is_regular_file(r->executable));
    const fs::Path res = app / "Contents" / "Resources";
    CHECK(std::filesystem::is_regular_file(res / "game" / "game.vpak"));
    CHECK(std::filesystem::is_regular_file(res / "export.json"));
    CHECK(std::filesystem::is_regular_file(res / "THIRD_PARTY_NOTICES.txt"));
    CHECK(std::filesystem::is_regular_file(res / "CREDITS.md"));
    CHECK_FALSE(std::filesystem::exists(tmp.path / "out" / "game"));
    auto plist = fs::read_text(app / "Contents" / "Info.plist");
    REQUIRE(plist.ok());
    CHECK(plist->find("<key>CFBundleExecutable</key><string>Space_Game</string>") != std::string::npos);
    CHECK(plist->find("<key>CFBundleIconFile</key><string>Space_Game.icns</string>") != std::string::npos);
    auto icns = fs::read_binary(res / "Space_Game.icns");
    REQUIRE(icns.ok());
    REQUIRE(icns->size() > 8);
    CHECK(std::string(icns->begin(), icns->begin() + 4) == "icns");
    const std::uint32_t total = (std::uint32_t{(*icns)[4]} << 24) | (std::uint32_t{(*icns)[5]} << 16) | (std::uint32_t{(*icns)[6]} << 8) | (*icns)[7];
    CHECK(total == icns->size());
    // The player run from Contents/MacOS finds Contents/Resources/game; pack options read the
    // manifest next to it (signing key).
    CHECK(player::default_game_folder(app / "Contents" / "MacOS") == res / "game");
    CHECK(player::pack_open_options(res / "game", "").ok());
    // Re-exporting into the same folder is allowed (it holds a previous bundle export).
    CHECK(player::export_game(o).ok());
}

TEST_CASE("export: bundle helpers (ADR-0437)") {
    CHECK(player::bundle_identifier("My Game!") == "io.gamut.game.my-game");
    CHECK(player::bundle_identifier("***") == "io.gamut.game.game");
    const std::string plist = player::macos_info_plist("Tom & Jerry", "Tom_Jerry", "io.gamut.game.tom-jerry", "Tom_Jerry.icns", "1.0");
    CHECK(plist.find("Tom &amp; Jerry") != std::string::npos);
    CHECK(plist.find("APPL") != std::string::npos);
    CHECK(player::resolve_export_bundle("none", true) == "none");
    CHECK(player::resolve_export_bundle("app", false) == "app");
    CHECK(player::resolve_export_bundle("zip", true).empty());
#if defined(__APPLE__)
    CHECK(player::resolve_export_bundle("auto", true) == "app");
#else
    CHECK(player::resolve_export_bundle("auto", true) == "none");
#endif
    CHECK(player::resolve_export_bundle("auto", false) == "none");
    // A non-square icon is centred on a transparent square.
    render::Image wide{40, 10, std::vector<std::uint8_t>(40 * 10 * 4, 255)};
    auto icns = player::make_icns(wide);
    REQUIRE(icns.ok());
    CHECK_FALSE(player::make_icns(render::Image{}).ok());
    TempDir tmp("gamut_bundle_folder");
    CHECK(player::default_game_folder(tmp.path) == tmp.path / "game");
}

TEST_CASE("export: Windows version resources name the game (ADR-1375)") {
    player::WindowsVersionInfo vi;
    vi.product_name = "Caf\xC3\xA9 Quest \xF0\x9F\x8E\xAE"; // UTF-8 with a non-BMP character
    vi.original_filename = "Cafe Quest.exe";
    vi.version = "1.4.2-beta.7";
    vi.company_name = "Tiny Studio";
    const std::vector<std::uint8_t> res = player::make_windows_version_info(vi);
    const auto rd16 = [&](std::size_t at) { return static_cast<std::uint32_t>(res[at] | (res[at + 1] << 8)); };
    const auto rd32 = [&](std::size_t at) { return rd16(at) | (rd16(at + 2) << 16); };
    REQUIRE(res.size() > 92);
    CHECK(rd16(0) == res.size());
    // Walks the node tree, collecting String values by key and checking every length.
    std::map<std::u16string, std::u16string> strings;
    std::u16string root_key;
    std::uint32_t translation = 0;
    std::size_t fixed_at = 0;
    const auto key_at = [&](std::size_t at, std::size_t& end) {
        std::u16string k;
        for (end = at; rd16(end) != 0; end += 2) k.push_back(static_cast<char16_t>(rd16(end)));
        end += 2;
        return k;
    };
    std::function<void(std::size_t, std::size_t)> walk = [&](std::size_t at, std::size_t depth) {
        const std::size_t len = rd16(at), value_len = rd16(at + 2), type = rd16(at + 4);
        REQUIRE(at + len <= res.size());
        std::size_t p = 0;
        const std::u16string key = key_at(at + 6, p);
        p = (p + 3) & ~std::size_t{3};
        if (depth == 0) {
            root_key = key;
            fixed_at = p;
        }
        if (depth == 3 && type == 1) {
            std::u16string v;
            for (std::size_t i = 0; i + 1 < value_len; ++i) v.push_back(static_cast<char16_t>(rd16(p + i * 2)));
            CHECK(rd16(p + (value_len - 1) * 2) == 0);
            strings[key] = v;
            return;
        }
        if (key == u"Translation") {
            translation = rd32(p);
            return;
        }
        p += type == 1 ? value_len * 2 : value_len;
        while (true) {
            p = (p + 3) & ~std::size_t{3};
            if (p >= at + len) break;
            walk(p, depth + 1);
            p += rd16(p);
        }
        CHECK(p == ((at + len + 3) & ~std::size_t{3}));
    };
    walk(0, 0);
    CHECK(root_key == u"VS_VERSION_INFO");
    CHECK(rd32(fixed_at) == 0xFEEF04BD);
    CHECK(rd32(fixed_at + 8) == ((1u << 16) | 4u)); // file version 1.4.2.0
    CHECK(rd32(fixed_at + 12) == (2u << 16));
    CHECK(rd32(fixed_at + 16) == ((1u << 16) | 4u)); // product version
    CHECK(rd32(fixed_at + 36) == 1);                 // VFT_APP
    CHECK(translation == 0x04B00409);
    CHECK(strings[u"ProductName"] == u"Caf\u00E9 Quest \U0001F3AE");
    CHECK(strings[u"FileDescription"] == strings[u"ProductName"]);
    CHECK(strings[u"FileVersion"] == u"1.4.2-beta.7");
    CHECK(strings[u"ProductVersion"] == u"1.4.2-beta.7");
    CHECK(strings[u"OriginalFilename"] == u"Cafe Quest.exe");
    CHECK(strings[u"InternalName"] == u"Cafe Quest");
    CHECK(strings[u"CompanyName"] == u"Tiny Studio");
    CHECK_FALSE(strings.contains(u"LegalCopyright")); // empty values are left out
    // Malformed UTF-8 becomes U+FFFD without eating the next character, and a code point past
    // U+10FFFF or an encoded surrogate is not turned into a broken pair (ADR-1433). A very long
    // name is cut so every 16-bit length still holds the resource's size.
    {
        player::WindowsVersionInfo bad;
        bad.product_name = std::string("\xC3" "A\xF4\x90\x80\x80" "B\xED\xA0\x80" "C\xC0\xAF" "D\xF0\x9F\x8E", 17);
        bad.company_name = std::string(40000, 'x');
        bad.original_filename = "\xE2\x82\xAC.exe"; // the euro sign
        const auto r2 = player::make_windows_version_info(bad);
        const auto r16 = [&](std::size_t at) { return static_cast<std::uint32_t>(r2[at] | (r2[at + 1] << 8)); };
        REQUIRE(r2.size() > 92);
        CHECK(r16(0) == r2.size());
        CHECK(r2.size() < 65536);
        // The values sit in the bytes as NUL-terminated UTF-16 after their keys.
        const auto value_of = [&](std::u16string_view key) {
            std::u16string all;
            for (std::size_t at = 0; at + 1 < r2.size(); at += 2) all.push_back(static_cast<char16_t>(r16(at)));
            std::u16string k(key);
            k.push_back(0);
            const auto at = all.find(k);
            if (at == std::u16string::npos) return std::u16string();
            std::size_t p = at + k.size();
            while (p < all.size() && all[p] == 0) ++p; // padding to 32 bits
            return all.substr(p, all.find(char16_t(0), p) - p);
        };
        CHECK(value_of(u"ProductName") == u"\uFFFDA\uFFFD\uFFFD\uFFFD\uFFFDB\uFFFD\uFFFD\uFFFDC\uFFFD\uFFFDD\uFFFD\uFFFD\uFFFD");
        const std::u16string company = value_of(u"CompanyName");
        CHECK(company.size() == 1024);
        CHECK(company.find_first_not_of(u'x') == std::u16string::npos);
        CHECK(value_of(u"OriginalFilename") == u"\u20AC.exe");
    }
    // A version without numbers keeps 0.0.0.0.
    vi.version = "dev";
    const auto dev = player::make_windows_version_info(vi);
    CHECK(dev[fixed_at + 8] == 0);
    CHECK_FALSE(player::set_windows_executable_version("x.exe", std::vector<std::uint8_t>{1, 2, 3}).ok());
#if defined(_WIN32)
    TempDir tmp("gamut_exe_version");
    wchar_t self[MAX_PATH * 4]{};
    const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH * 4);
    const fs::Path copy = tmp.path / "copy.exe";
    REQUIRE(std::filesystem::copy_file(fs::Path(std::wstring(self, n)), copy));
    const Status st = player::set_windows_executable_version(copy, res);
    REQUIRE_MESSAGE(st.ok(), (st.ok() ? "" : st.error().message));
    HMODULE m = LoadLibraryExW(copy.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    REQUIRE(m != nullptr);
    HRSRC r = FindResourceW(m, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16));
    REQUIRE(r != nullptr);
    REQUIRE(SizeofResource(m, r) == res.size());
    CHECK(std::memcmp(LockResource(LoadResource(m, r)), res.data(), res.size()) == 0);
    FreeLibrary(m);
#else
    CHECK(player::set_windows_executable_version("x.exe", res).error().code == ErrorCode::Unsupported);
#endif
}

TEST_CASE("export: Windows icon files and executable icons (ADR-0438)") {
    render::Image src{100, 80, std::vector<std::uint8_t>(100 * 80 * 4, 200)};
    auto ico = player::make_ico(src);
    REQUIRE(ico.ok());
    const auto rd16 = [&](std::size_t at) { return static_cast<std::uint32_t>((*ico)[at] | ((*ico)[at + 1] << 8)); };
    const auto rd32 = [&](std::size_t at) { return rd16(at) | (rd16(at + 2) << 16); };
    CHECK(rd16(0) == 0);
    CHECK(rd16(2) == 1);
    REQUIRE(rd16(4) == 6);
    CHECK((*ico)[6] == 16);              // first entry 16 px
    CHECK((*ico)[6 + 5 * 16] == 0);      // last entry 256 px (stored as 0)
    const std::uint32_t png_at = rd32(6 + 5 * 16 + 12);
    CHECK((*ico)[png_at + 1] == 'P');    // 256 px member is a PNG
    const std::uint32_t dib_at = rd32(6 + 12);
    CHECK(rd32(dib_at) == 40);           // 16 px member is a DIB with a BITMAPINFOHEADER
    CHECK(rd32(dib_at + 8) == 32);       // ... of double height (XOR + AND mask)
    CHECK(rd32(6 + 5 * 16 + 12) + rd32(6 + 5 * 16 + 8) == ico->size());
    const std::vector<std::uint8_t> junk{1, 2, 3};
    CHECK_FALSE(player::set_windows_executable_icon("x.exe", junk).ok());
#if defined(_WIN32)
    // Replace the icon of a copy of this test executable and read it back.
    TempDir tmp("gamut_exe_icon");
    wchar_t self[MAX_PATH * 4]{};
    const DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH * 4);
    const fs::Path copy = tmp.path / "copy.exe";
    REQUIRE(std::filesystem::copy_file(fs::Path(std::wstring(self, n)), copy));
    const Status st = player::set_windows_executable_icon(copy, *ico);
    REQUIRE_MESSAGE(st.ok(), (st.ok() ? "" : st.error().message));
    HMODULE m = LoadLibraryExW(copy.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    REQUIRE(m != nullptr);
    std::size_t groups = 0;
    EnumResourceNamesW(m, MAKEINTRESOURCEW(14), [](HMODULE, LPCWSTR, LPWSTR, LONG_PTR p) -> BOOL { ++*reinterpret_cast<std::size_t*>(p); return TRUE; },
                       reinterpret_cast<LONG_PTR>(&groups));
    HRSRC r = FindResourceW(m, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(14));
    CHECK(groups == 1);
    if (r) {
        const auto* bytes = static_cast<const std::uint8_t*>(LockResource(LoadResource(m, r)));
        CHECK((bytes[4] | (bytes[5] << 8)) == 6);
    }
    FreeLibrary(m);
#else
    CHECK(player::set_windows_executable_icon("x.exe", *ico).error().code == ErrorCode::Unsupported);
#endif
}

TEST_CASE("export: --bundle appimage builds an AppDir and runs appimagetool (ADR-0439)") {
    CHECK(player::resolve_export_bundle("appimage", true) == "appimage");
    const std::string entry = player::linux_desktop_entry("Space\nGame", "Space_Game");
    CHECK(entry.starts_with("[Desktop Entry]\n"));
    CHECK(entry.find("Name=Space Game\n") != std::string::npos);
    CHECK(entry.find("Exec=Space_Game\n") != std::string::npos);
    CHECK(entry.find("Categories=Game;\n") != std::string::npos);
#if !defined(_WIN32)
    TempDir tmp("gamut_export_appimage");
    const fs::Path src = make_project(tmp.path);
    const fs::Path fake_player = tmp.path / "fake_player";
    REQUIRE(fs::write_text_atomic(fake_player, "#!/bin/sh\n").ok());
    // Stand-in for appimagetool: records the AppDir's files as the "AppImage".
    const fs::Path tool = tmp.path / "fake_appimagetool";
    REQUIRE(fs::write_text_atomic(tool, "#!/bin/sh\n[ \"$1\" = --no-appstream ] || exit 3\ncd \"$2\" && find . -type f | sort > \"$3\"\n").ok());
    std::filesystem::permissions(tool, std::filesystem::perms::owner_all);
    ::setenv("GAMUT_APPIMAGETOOL", tool.c_str(), 1);
    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "out";
    o.player_executable = fake_player;
    o.executable_name = "Space Game";
    o.bundle = "appimage";
    auto r = player::export_game(o);
    ::unsetenv("GAMUT_APPIMAGETOOL");
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    CHECK(r->executable == tmp.path / "out" / "Space_Game.AppImage");
    CHECK_FALSE(std::filesystem::exists(tmp.path / "out" / "Space_Game.AppDir")); // removed once packed
    auto listing = fs::read_text(r->executable);
    REQUIRE(listing.ok());
    for (const char* f : {"./AppRun\n", "./Space_Game.desktop\n", "./Space_Game.png\n", "./.DirIcon\n", "./usr/bin/Space_Game\n",
                          "./usr/bin/game/game.vpak\n", "./usr/bin/export.json\n", "./usr/bin/THIRD_PARTY_NOTICES.txt\n"})
        CHECK_MESSAGE(listing->find(f) != std::string::npos, f);
    // Re-export over it; a missing tool fails before any work.
    ::setenv("GAMUT_APPIMAGETOOL", tool.c_str(), 1);
    CHECK(player::export_game(o).ok());
    ::unsetenv("GAMUT_APPIMAGETOOL");
    const char* path = std::getenv("PATH");
    const std::string saved = path ? path : "";
    ::setenv("PATH", "/nonexistent", 1);
    auto missing = player::export_game(o);
    ::setenv("PATH", saved.c_str(), 1);
    REQUIRE_FALSE(missing.ok());
    CHECK(missing.error().message.find("appimagetool") != std::string::npos);
#endif
}

TEST_CASE("player: scripted keys parse taps and held ranges (ADR-0952)") {
    auto k = gamut::player::parse_scripted_keys("Space@5, D@20-120,Left@0-2");
    REQUIRE(k);
    REQUIRE(k->size() == 3);
    CHECK((*k)[0].key == "Space");
    CHECK((*k)[0].from == 5);
    CHECK((*k)[0].to == 6);
    CHECK((*k)[1].from == 20);
    CHECK((*k)[1].to == 120);
    CHECK((*k)[2].key == "Left");
    CHECK(gamut::player::parse_scripted_keys("")->empty());
    CHECK_FALSE(gamut::player::parse_scripted_keys("Space"));
    CHECK_FALSE(gamut::player::parse_scripted_keys("NotAKey@3"));
    CHECK_FALSE(gamut::player::parse_scripted_keys("D@9-4"));
    CHECK_FALSE(gamut::player::parse_scripted_keys("D@4x"));
    // ADR-1425: signs, spaces and overflow are refused instead of wrapping to a frame near 2^64.
    CHECK_FALSE(gamut::player::parse_scripted_keys("D@-3"));
    CHECK_FALSE(gamut::player::parse_scripted_keys("D@+3"));
    CHECK_FALSE(gamut::player::parse_scripted_keys("D@ 3"));
    CHECK_FALSE(gamut::player::parse_scripted_keys("D@2--1"));
    CHECK_FALSE(gamut::player::parse_scripted_keys("D@99999999999999999999"));
    CHECK_FALSE(gamut::player::parse_scripted_keys("D@18446744073709551615"));
    auto last = gamut::player::parse_scripted_keys("D@18446744073709551614");
    REQUIRE(last);
    CHECK((*last)[0].to == 18446744073709551615ull);
}

TEST_CASE("export presets save, load and drive an export (ADR-0965)") {
    TempDir tmp("gamut_export_presets");
    const fs::Path project = make_project(tmp.path);
    // No file: no presets, not an error.
    auto none = player::load_export_presets(project);
    REQUIRE(none);
    CHECK(none->empty());

    std::vector<player::ExportPreset> presets(3);
    presets[0].name = "Web";
    presets[0].target = "web";
    presets[0].output = "../builds/web";
    presets[0].compression_level = 19;
    presets[1].name = "Pack for CI";
    presets[1].target = "all";
    presets[1].output = "../builds/all";
    presets[1].compress_textures = false;
    presets[2].name = "Pack for CI"; // duplicate names are refused
    presets[2].output = "x";
    CHECK_FALSE(player::save_export_presets(project, presets).ok());
    presets.pop_back();
    REQUIRE(player::save_export_presets(project, presets).ok());
    auto loaded = player::load_export_presets(project);
    REQUIRE(loaded);
    REQUIRE(loaded->size() == 2);
    CHECK((*loaded)[0].target == "web");
    CHECK((*loaded)[0].compression_level == 19);
    CHECK_FALSE((*loaded)[1].compress_textures);
    CHECK(player::find_export_preset(*loaded, "Pack for CI") == &(*loaded)[1]);
    CHECK(player::find_export_preset(*loaded, "nope") == nullptr);

    // Options: paths resolve from the project folder.
    auto web = player::export_options_for((*loaded)[0], project);
    REQUIRE(web);
    CHECK(web->target == "web");
    CHECK(web->output == (tmp.path / "builds" / "web").lexically_normal());

    // Invalid presets say why.
    player::ExportPreset bad;
    bad.name = "Bad";
    bad.target = "ps5";
    bad.compression_level = 40;
    CHECK(player::validate_export_preset(bad).size() == 3); // target, output, level
    CHECK_FALSE(player::export_options_for(bad, project));

    // The preset exports: a pack with the cooked cache as is.
    auto all = player::export_options_for((*loaded)[1], project);
    REQUIRE(all);
    auto r = player::export_game(*all);
    REQUIRE_MESSAGE(r, r.error().message);
    CHECK(r->executable.empty());
    CHECK(std::filesystem::exists(tmp.path / "builds" / "all" / "game" / "game.vpak"));
    // The presets file is project metadata, not game content.
    auto pk = pack::Pack::open(r->pack);
    REQUIRE(pk);
    for (const auto& e : (*pk)->entries()) CHECK(e.path.find("export_presets") == std::string::npos);

    // Malformed and future files are errors that name the file.
    REQUIRE(fs::write_text_atomic(project / player::kExportPresetsFile, "{\"version\": 9, \"presets\": []}").ok());
    auto future = player::load_export_presets(project);
    REQUIRE_FALSE(future);
    CHECK(future.error().message.find("export_presets.json") != std::string::npos);
    REQUIRE(fs::write_text_atomic(project / player::kExportPresetsFile, "[1, 2").ok());
    CHECK_FALSE(player::load_export_presets(project));
}

TEST_CASE("export: shaders are precompiled into game/shader_cache and the player reads them (ADR-1529)") {
    namespace sc = gamut::shadercompiler;
    TempDir tmp("gamut_export_shader_cache");
    project::register_components();
    const fs::Path src = tmp.path / "src";
    REQUIRE(project::Project::create(src, "Lava", "nocode3d").ok());
    const fs::Path fake_player = tmp.path / "fake_player";
    REQUIRE(fs::write_text_atomic(fake_player, "#!/bin/sh\n").ok());
    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "out";
    o.player_executable = fake_player;
    o.bundle = "none";
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    const fs::Path cache = tmp.path / "out" / "game" / std::string(player::kShaderCacheFolder);
    CHECK(r->baked_shaders > 0);
    std::size_t files = 0;
    for (const auto& e : std::filesystem::directory_iterator(cache)) files += e.path().extension() == ".vxsc" ? 1 : 0;
    CHECK(files == r->baked_shaders);
    auto manifest = json::parse(fs::read_text(tmp.path / "out" / "export.json").value());
    REQUIRE(manifest.ok());
    CHECK((*manifest)["baked_shaders"].as_number() == static_cast<double>(r->baked_shaders));

    // What the player compiles (same names, the asset database path, and backends) is served from
    // the baked layer.
    const std::filesystem::path previous = sc::cache_directory();
    const auto previous_layers = sc::read_only_cache_directories();
    sc::set_cache_directory({});
    sc::set_read_only_cache_directories({cache});
    sc::reset_cache_stats();
    const std::string lava = fs::read_text(src / "assets" / "shaders" / "lava.vshader").value();
    // The export bakes the backends this platform's player uses: Metal on Apple, Vulkan and GLES elsewhere.
#if defined(__APPLE__)
    const rhi::Backend native = rhi::Backend::Metal;
#else
    const rhi::Backend native = rhi::Backend::Vulkan;
#endif
    CHECK(runtime::compile_surface_program(lava, "shaders/lava.vshader", native).ok());
    CHECK(runtime::compile_surface_program(terrain::terrain_surface_code(true), "terrain", native).ok());
#if !defined(__APPLE__)
    CHECK(runtime::compile_surface_program(lava, "shaders/lava.vshader", rhi::Backend::GLES).ok());
#endif
    CHECK(sc::cache_stats().compiles == 0);
    CHECK(sc::cache_stats().baked_hits > 0);
    sc::set_read_only_cache_directories(previous_layers);
    sc::set_cache_directory(previous);

    // Turned off, or a pack-only export: no folder, and a previous one is removed.
    o.bake_shaders = false;
    auto off = player::export_game(o);
    REQUIRE(off.ok());
    CHECK(off->baked_shaders == 0);
    CHECK_FALSE(std::filesystem::exists(cache));
    o.bake_shaders = true;
    o.include_player = false;
    auto pack_only = player::export_game(o);
    REQUIRE(pack_only.ok());
    CHECK(pack_only->baked_shaders == 0);
    CHECK_FALSE(std::filesystem::exists(cache));
}

TEST_CASE("export: the pack signer is written into the shipped player, which then ignores export.json (ADR-2622)") {
    // This test binary links the player library, so it carries the (blank) slot itself: a copy
    // of it has exactly one, proving the compiler kept the marker and the 48 bytes behind it.
    CHECK_FALSE(player::embedded_pack_key().has_value());
    TempDir tmp("gamut_export_embed");
    auto key = pack::generate_signing_key();
    REQUIRE(key.ok());
    const fs::Path self_copy = tmp.path / "self_copy.bin";
    std::filesystem::copy_file(fs::executable_path(), self_copy);
    auto self_slots = player::embed_pack_key(self_copy, key->public_key());
    REQUIRE_MESSAGE(self_slots.ok(), (self_slots.ok() ? "" : self_slots.error().message));
    CHECK(*self_slots == 1);

    // A stand-in player with two slots (the two slices of a universal macOS binary).
    const std::string marker = player::embedded_key_marker();
    REQUIRE(marker.size() == 16);
    std::string body = "#!/bin/sh\nexit 0\n";
    const std::size_t first = body.size() + 5;
    body += std::string(5, 'x') + marker + std::string(48, '\0') + "middle" + marker + std::string(48, '\0') + "tail";
    const std::size_t second = body.find(marker, first + 1);
    const fs::Path fake_player = tmp.path / "fake_player";
    REQUIRE(fs::write_text_atomic(fake_player, body).ok());

    const fs::Path src = make_project(tmp.path);
    const fs::Path key_file = tmp.path / "game.key";
    REQUIRE(pack::save_signing_key(*key, key_file).ok());
    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "out";
    o.player_executable = fake_player;
    o.executable_name = "Signed";
    o.bundle = "none";
    o.bake_shaders = false;
    o.signing_key = key_file;
    auto r = player::export_game(o);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    CHECK(r->key_embedded);
    CHECK(r->hook_commands.empty());
    auto shipped = fs::read_text(r->executable);
    REQUIRE(shipped.ok());
    REQUIRE(shipped->size() == body.size());
    const std::string expected(reinterpret_cast<const char*>(key->public_key().data()), 32);
    CHECK(shipped->substr(first + 16, 32) == expected);
    CHECK(shipped->substr(second + 16, 32) == expected);
    CHECK(shipped->substr(second + 48) == std::string(16, '\0') + "tail"); // nothing else moved
    auto manifest = json::parse(fs::read_text(tmp.path / "out" / "export.json").value());
    REQUIRE(manifest.ok());
    CHECK((*manifest)["signing_key_embedded"].as_bool(false));
    // The source player is untouched.
    CHECK(fs::read_text(fake_player).value() == body);

    // A player with no slot still exports, with a warning, and the key stays in export.json only.
    const fs::Path old_player = tmp.path / "old_player";
    REQUIRE(fs::write_text_atomic(old_player, "#!/bin/sh\n").ok());
    o.player_executable = old_player;
    o.output = tmp.path / "old";
    auto old = player::export_game(o);
    REQUIRE(old.ok());
    CHECK_FALSE(old->key_embedded);
    CHECK(std::any_of(old->warnings.begin(), old->warnings.end(),
                      [](const std::string& w) { return w.find("only in export.json") != std::string::npos; }));

    // A player with a key in its slot trusts that key alone: an export.json naming another signer
    // (an attacker's pack and manifest) changes nothing. An explicit --pack-key still wins.
    auto attacker = pack::generate_signing_key();
    REQUIRE(attacker.ok());
    const fs::Path game = tmp.path / "out" / "game";
    (*manifest).set("signing_public_key", pack::to_hex(attacker->public_key()));
    REQUIRE(fs::write_text_atomic(tmp.path / "out" / "export.json", json::stringify(*manifest, true)).ok());
    auto before = player::pack_open_options(game);
    REQUIRE(before.ok());
    CHECK(before->trusted_keys.at(0) == attacker->public_key()); // a blank slot reads export.json
    player::set_embedded_pack_key_for_tests(key->public_key());
    auto after = player::pack_open_options(game);
    auto explicit_key = player::pack_open_options(game, pack::to_hex(attacker->public_key()));
    player::set_embedded_pack_key_for_tests(std::nullopt);
    REQUIRE(after.ok());
    REQUIRE(after->trusted_keys.size() == 1);
    CHECK(after->trusted_keys[0] == key->public_key());
    CHECK(pack::Pack::open(game / "game.vpak", *after).ok());
    REQUIRE(explicit_key.ok());
    CHECK(explicit_key->trusted_keys.at(0) == attacker->public_key());
    CHECK_FALSE(player::embedded_pack_key().has_value());
}

TEST_CASE("export: sign and notarize hooks run over the finished export; dry runs only list them (ADR-2622)") {
    // Command lines split like a shell's words, without a shell.
    auto words = player::split_command_line(R"(codesign --sign "Developer ID: A \"B\"" 'x y'  {path})");
    REQUIRE(words.ok());
    CHECK(*words == std::vector<std::string>{"codesign", "--sign", "Developer ID: A \"B\"", "x y", "{path}"});
    CHECK(player::split_command_line("").value().empty());
    CHECK(player::split_command_line("a \"\" b").value() == std::vector<std::string>{"a", "", "b"});
    CHECK_FALSE(player::split_command_line("sign \"open").ok());
    player::HookPaths hp{fs::Path("/o/Game.app"), fs::Path("/o/Game.app/Contents/MacOS/Game"), fs::Path("/o")};
    const std::vector<std::string> cmd{"tool", "{path}", "--exe={executable}", "{output}/log {output}"};
    CHECK(player::expand_hook(cmd, hp) ==
          std::vector<std::string>{"tool", fs::Path("/o/Game.app").string(), "--exe=" + fs::Path("/o/Game.app/Contents/MacOS/Game").string(),
                                   fs::Path("/o").string() + "/log " + fs::Path("/o").string()});
    CHECK(player::format_command(std::vector<std::string>{"a", "b c", "d\"e"}) == R"(a "b c" "d\"e")");

    TempDir tmp("gamut_export_hooks");
    const fs::Path src = make_project(tmp.path);
    const fs::Path fake_player = tmp.path / "fake_player";
    REQUIRE(fs::write_text_atomic(fake_player, "#!/bin/sh\n").ok());
    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "out";
    o.player_executable = fake_player;
    o.executable_name = "Hooked";
    o.bundle = "none";
    o.bake_shaders = false;
    // Hooks need something to sign.
    o.sign_command = {"true"};
    o.include_player = false;
    auto pack_only = player::export_game(o);
    REQUIRE_FALSE(pack_only.ok());
    CHECK(pack_only.error().message.find("ADR-2622") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(tmp.path / "out" / "export.json"));
    o.include_player = true;

    // Dry run: the commands are listed with the paths filled in and nothing runs.
    o.sign_command = {"no_such_signing_tool_2622", "--sign", "{path}"};
    o.notarize_command = {"no_such_notary_2622", "{output}"};
    o.dry_run_hooks = true;
    auto dry = player::export_game(o);
    REQUIRE_MESSAGE(dry.ok(), (dry.ok() ? "" : dry.error().message));
    REQUIRE(dry->hook_commands.size() == 2);
    CHECK(dry->hook_commands[0] ==
          player::format_command(std::vector<std::string>{"no_such_signing_tool_2622", "--sign", dry->executable.string()}));
    CHECK(dry->hook_commands[1].starts_with("no_such_notary_2622 "));
    // Not a dry run: a tool that cannot be started fails the export.
    o.dry_run_hooks = false;
    auto missing = player::export_game(o);
    REQUIRE_FALSE(missing.ok());
    CHECK(missing.error().message.find("sign command") != std::string::npos);
#if !defined(_WIN32)
    // Stand-ins for codesign and notarytool: each appends its arguments and what it can see,
    // so the log shows the order and that the export was complete when signing started.
    const fs::Path log = tmp.path / "hooks.log";
    const fs::Path signer = tmp.path / "fake_sign.sh";
    REQUIRE(fs::write_text_atomic(signer, "#!/bin/sh\necho \"sign $1 $(test -f export.json && echo manifest)\" >> \"$2\"\n").ok());
    const fs::Path notary = tmp.path / "fake_notary.sh";
    REQUIRE(fs::write_text_atomic(notary, "#!/bin/sh\necho \"notarize $1\" >> \"$2\"\necho rejected: $3\n[ \"$3\" = ok ]\n").ok());
    std::filesystem::permissions(signer, std::filesystem::perms::owner_all);
    std::filesystem::permissions(notary, std::filesystem::perms::owner_all);
    o.sign_command = {signer.string(), "{executable}", log.string()};
    o.notarize_command = {notary.string(), "{path}", log.string(), "ok"};
    auto ran = player::export_game(o);
    REQUIRE_MESSAGE(ran.ok(), (ran.ok() ? "" : ran.error().message));
    CHECK(fs::read_text(log).value() == std::format("sign {} manifest\nnotarize {}\n", ran->executable.string(), ran->executable.string()));
    // A failing hook fails the export and carries its output.
    o.notarize_command.back() = "bad";
    auto failed = player::export_game(o);
    REQUIRE_FALSE(failed.ok());
    CHECK(failed.error().message.find("notarize command failed (exit code 1)") != std::string::npos);
    CHECK(failed.error().message.find("rejected: bad") != std::string::npos);
#endif
}

TEST_CASE("export presets keep sign and notarize commands (ADR-2622)") {
    TempDir tmp("gamut_export_preset_hooks");
    player::ExportPreset p;
    p.name = "mac";
    p.output = "out";
    p.sign_command = {"codesign", "--force", "--options", "runtime", "--sign", "Developer ID Application: Me", "{path}"};
    p.notarize_command = {"xcrun", "notarytool", "submit", "{path}.zip", "--wait"};
    REQUIRE(player::save_export_presets(tmp.path, std::vector<player::ExportPreset>{p}).ok());
    auto loaded = player::load_export_presets(tmp.path);
    REQUIRE(loaded.ok());
    REQUIRE(loaded->size() == 1);
    CHECK((*loaded)[0].sign_command == p.sign_command);
    CHECK((*loaded)[0].notarize_command == p.notarize_command);
    auto o = player::export_options_for((*loaded)[0], tmp.path);
    REQUIRE(o.ok());
    CHECK(o->sign_command == p.sign_command);
    CHECK(o->notarize_command == p.notarize_command);
}

namespace {
std::string le(std::uint32_t v, int bytes) {
    std::string s;
    for (int i = 0; i < bytes; ++i) s += static_cast<char>((v >> (8 * i)) & 0xff);
    return s;
}
std::string be(std::uint32_t v) {
    std::string s;
    for (int i = 3; i >= 0; --i) s += static_cast<char>((v >> (8 * i)) & 0xff);
    return s;
}
// Just enough of an executable header for detect_executable_platform, plus a key slot.
std::string fake_elf(std::uint16_t machine) {
    std::string h = std::string("\x7f" "ELF\x02\x01\x01", 7) + std::string(9, '\0') + le(2, 2) + le(machine, 2);
    return h + std::string(64 - h.size(), '\0');
}
std::string fake_pe(std::uint16_t machine) {
    std::string h = "MZ" + std::string(0x3A, '\0') + le(0x40, 4) + std::string("PE\0\0", 4) + le(machine, 2);
    return h + std::string(128 - h.size(), '\0');
}
std::string fake_macho(std::uint32_t cputype) { return le(0xFEEDFACFu, 4) + le(cputype, 4) + std::string(56, '\0'); }
} // namespace

TEST_CASE("export: executable headers name the OS and CPU a player was built for (ADR-2623)") {
    TempDir tmp("gamut_export_detect");
    const auto detect = [&](const std::string& bytes) {
        const fs::Path f = tmp.path / "exe";
        REQUIRE(fs::write_text_atomic(f, bytes).ok());
        return player::detect_executable_platform(f);
    };
    const auto is = [&](const std::string& bytes, const char* os, const char* arch) {
        auto d = detect(bytes);
        REQUIRE_MESSAGE(d.ok(), (d.ok() ? "" : d.error().message));
        CHECK(d->os == os);
        CHECK(d->arch == arch);
    };
    is(fake_elf(0x3E), "linux", "x86_64");
    is(fake_elf(0xB7), "linux", "arm64");
    is(fake_elf(0x08), "linux", "other");
    is(fake_pe(0x8664), "windows", "x86_64");
    is(fake_pe(0xAA64), "windows", "arm64");
    is(fake_macho(0x0100000Cu), "macos", "arm64");
    is(fake_macho(0x01000007u), "macos", "x86_64");
    is(be(0xCAFEBABEu) + be(2) + be(0x01000007u) + std::string(52, '\0'), "macos", "universal");
    is(be(0xCAFEBABEu) + be(1) + be(0x0100000Cu) + std::string(52, '\0'), "macos", "arm64");
    CHECK_FALSE(detect(be(0xCAFEBABEu) + be(0x34) + std::string(56, '\0')).ok()); // a Java class file
    CHECK_FALSE(detect("#!/bin/sh\nexit 0\n").ok());
    CHECK_FALSE(detect("MZ").ok());
    CHECK_FALSE(player::detect_executable_platform(tmp.path / "missing").ok());
    // This test binary is a native executable of the host.
    auto self = player::detect_executable_platform(fs::executable_path());
    REQUIRE(self.ok());
    CHECK(self->os == build::platform());
    CHECK(self->arch == build::architecture());

    CHECK(player::resolve_export_platform("auto") == build::platform());
    CHECK(player::resolve_export_platform("") == build::platform());
    CHECK(player::resolve_export_platform("windows") == "windows");
    CHECK(player::resolve_export_platform("macos") == "macos");
    CHECK(player::resolve_export_platform("linux") == "linux");
    CHECK(player::resolve_export_platform("android").empty());
    CHECK(player::resolve_export_bundle("auto", true, "macos") == "app");
    CHECK(player::resolve_export_bundle("auto", false, "macos") == "none");
    CHECK(player::resolve_export_bundle("auto", true, "windows") == "none");
    CHECK(player::resolve_export_bundle("auto", true, "linux") == "none");
}

TEST_CASE("export: a game for another desktop OS is exported from this one with that OS's player (ADR-2623)") {
    TempDir tmp("gamut_export_cross");
    const fs::Path src = make_project(tmp.path);
    const std::string marker = player::embedded_key_marker();
    const fs::Path win_player = tmp.path / "gamut_player.exe";
    REQUIRE(fs::write_text_atomic(win_player, fake_pe(0x8664) + marker + std::string(48, '\0')).ok());
    const fs::Path mac_player = tmp.path / "gamut_player_mac";
    REQUIRE(fs::write_text_atomic(mac_player, fake_macho(0x0100000Cu) + marker + std::string(48, '\0')).ok());
    auto key = pack::generate_signing_key();
    REQUIRE(key.ok());
    const fs::Path key_file = tmp.path / "game.key";
    REQUIRE(pack::save_signing_key(*key, key_file).ok());

    // Windows: the platform comes from the player's PE header; the executable gets .exe and the
    // signer, and export.json names the platform.
    player::ExportOptions o;
    o.project = src;
    o.output = tmp.path / "windows";
    o.player_executable = win_player;
    o.executable_name = "Cross";
    o.signing_key = key_file;
    o.bake_shaders = false;
    auto w = player::export_game(o);
    REQUIRE_MESSAGE(w.ok(), (w.ok() ? "" : w.error().message));
    CHECK(w->executable == tmp.path / "windows" / "Cross.exe");
    CHECK(w->bundle.empty());
    CHECK(w->platform == "windows-x86_64");
    CHECK(w->key_embedded);
    auto wm = json::parse(fs::read_text(tmp.path / "windows" / "export.json").value());
    REQUIRE(wm.ok());
    CHECK((*wm)["platform"].as_string() == "windows-x86_64");
    CHECK((*wm)["executable"].as_string() == "Cross.exe");
    const bool resources_warned = std::any_of(w->warnings.begin(), w->warnings.end(),
                                              [](const std::string& s) { return s.find("only be set when exporting on Windows") != std::string::npos; });
#if defined(_WIN32)
    CHECK_FALSE(resources_warned);
#else
    CHECK(resources_warned);
#endif

    // macOS: an arm64 Mach-O player makes "auto" packaging a .app bundle, and the shader cache is
    // baked for Metal.
    o.output = tmp.path / "macos";
    o.player_executable = mac_player;
    o.platform = "macos";
    o.bake_shaders = true;
    auto m = player::export_game(o);
    REQUIRE_MESSAGE(m.ok(), (m.ok() ? "" : m.error().message));
    CHECK(m->bundle == tmp.path / "macos" / "Cross.app");
    CHECK(m->executable == tmp.path / "macos" / "Cross.app" / "Contents" / "MacOS" / "Cross");
    CHECK(m->platform == "macos-arm64");
    CHECK(m->key_embedded);
    CHECK(std::filesystem::is_regular_file(tmp.path / "macos" / "Cross.app" / "Contents" / "Info.plist"));
    CHECK(m->baked_shaders > 0);
    o.bake_shaders = false;

    // A player built for another OS than the one named, a bundle for the wrong OS, a web export
    // with a platform, an unknown platform, and another OS without its player all fail before
    // anything is written.
    o.output = tmp.path / "bad";
    o.platform = "linux";
    auto mismatch = player::export_game(o);
    REQUIRE_FALSE(mismatch.ok());
    CHECK(mismatch.error().message.find("built for macos, not linux") != std::string::npos);
    o.player_executable = win_player;
    o.platform = "windows";
    o.bundle = "app";
    auto wrong_bundle = player::export_game(o);
    REQUIRE_FALSE(wrong_bundle.ok());
    CHECK(wrong_bundle.error().message.find("app bundle is for macOS") != std::string::npos);
    o.bundle = "auto";
    o.platform = "beos";
    CHECK_FALSE(player::export_game(o).ok());
    o.platform = build::platform() == std::string_view("linux") ? "windows" : "linux";
    o.player_executable.clear();
    auto no_player = player::export_game(o);
    REQUIRE_FALSE(no_player.ok());
    CHECK(no_player.error().message.find("needs the") != std::string::npos);
    o.target = "web";
    auto web = player::export_game(o);
    REQUIRE_FALSE(web.ok());
    CHECK(web.error().message.find("takes no platform") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(tmp.path / "bad" / "export.json"));

    // Presets keep the platform.
    player::ExportPreset p;
    p.name = "windows";
    p.output = "out";
    p.platform = "windows";
    REQUIRE(player::save_export_presets(tmp.path, std::vector<player::ExportPreset>{p}).ok());
    auto loaded = player::load_export_presets(tmp.path);
    REQUIRE(loaded.ok());
    CHECK(loaded->at(0).platform == "windows");
    CHECK(player::export_options_for(loaded->at(0), tmp.path).value().platform == "windows");
    p.platform = "amiga";
    CHECK_FALSE(player::validate_export_preset(p).empty());
}
