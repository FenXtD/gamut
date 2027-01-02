// SPDX-License-Identifier: Apache-2.0
// `gamut` command-line tool: project creation, asset import, running games and inspection
// from a terminal or CI. Shares the project, asset and player modules with the editor.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/capture.hpp"
#include "gamut/anatomy/live_face.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/anatomy/mimic_fit.hpp"
#include "gamut/anatomy/tissue.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/gameui/localization_exchange.hpp"
#include "gamut/gameui/style.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/compute/compute.hpp"
#include "gamut/core/build_info.hpp"
#include "gamut/core/cli.hpp"
#include <charconv>
#include <cmath>
#include <limits>
#include <optional>
#include <cstdlib>
#include "gamut/core/crash.hpp"
#include "gamut/core/log.hpp"
#include "gamut/core/json.hpp"
#include "gamut/groom/alembic.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/fit.hpp"
#include "gamut/groom/mimic.hpp"
#include "gamut/core/pack.hpp"
#include "gamut/core/text_search.hpp"
#include "gamut/assets/size_audit.hpp"
#include "gamut/core/memory_snapshot.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/render/image.hpp"
#include "gamut/render/image_compare.hpp"
#include "gamut/gameplay/capture.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/dialogue.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/animation/eyes.hpp"
#include "gamut/animation/expression.hpp"
#include "gamut/terrain/terrain.hpp"
#include "gamut/traffic/traffic.hpp"
#include "gamut/tilemap/tilemap.hpp"
#include "gamut/ai/ai.hpp"
#include "gamut/sequencer/sequencer.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/net/net.hpp"
#include "gamut/net/profile_link.hpp"
#include "gamut/player/export_presets.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/player/bake_lighting.hpp"
#include "gamut/player/diagnostics.hpp"
#include "gamut/player/export.hpp"
#include "gamut/player/migrate.hpp"
#include "gamut/player/player.hpp"
#include "gamut/player/validate.hpp"
#include "gamut/plugin/plugin.hpp"
#include "gamut/project/project.hpp"
#include "gamut/project/characters.hpp"
#include "gamut/project/ci.hpp"
#include "gamut/project/vcs.hpp"
#include "gamut/project/tests.hpp"
#include "gamut/scene/merge.hpp"
#include "gamut/scene/prefab.hpp"
#include "gamut/assets/instantiate.hpp"
#include "gamut/core/process.hpp"
#include "gamut/assets/correctives.hpp"
#include "gamut/assets/blend_import.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/assets/model_file.hpp"
#include "gamut/assets/human_model.hpp"
#include "gamut/assets/photo_mesh.hpp"
#include "gamut/assets/reference_rigs.hpp"
#include "gamut/assets/skeleton.hpp"
#include "gamut/assets/sprite_atlas.hpp"
#include "gamut/assets/tiled_import.hpp"
#include "gamut/render/skinning.hpp"
#include "gamut/library/install.hpp"
#include "gamut/library/library.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/runtime/physics_ground_probe.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/runtime/world_streaming.hpp"
#include "gamut/player/procedural_graphs.hpp"
#include "gamut/procgen/city.hpp"
#include "gamut/procgen/pcg.hpp"
#include "gamut/procgen/tree.hpp"
#include "gamut/platform/platform.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/script/dap.hpp"
#include "gamut/script/script.hpp"
#include "gamut/world/world.hpp"

#include <array>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <chrono>
#include <charconv>
#include <cmath>
#include <format>
#include <csignal>
#include <filesystem>
#include <memory>
#include <optional>
#include <thread>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

using namespace gamut;

namespace {

constexpr const char* kUsage =
    "usage: gamut <command> [options]\n"
    "\n"
    "commands:\n"
    "  new <folder> [--template empty|empty2d] [--name NAME] [--character mannequin_m|none]\n"
    "      [--helmet auto|on|off]                                 ...the player's head: helmet or bare\n"
    "  templates                                                  list project templates\n"
    "  info <project>                                             show project settings, scenes, assets\n"
    "  import <project>                                           import changed assets (exit 1 on failure)\n"
    "  run <project> [--scene S] [--frames N] [--screenshot PNG] [--quality TIER] [--profile F] [--trace F]  play a scene\n"
    "      [--profile-port P] [--profile-password W]              ...stream live frame reports (Studio Profiler > Remote, profile-watch)\n"
    "      [--capture-dir DIR] [--capture-every N] [--capture-hdr] [--render-report F.json]  ...capture frames, report the rendering path\n"
    "      [--video F.mp4] [--video-fps N]  ...record a video with audio (ffmpeg)\n"
    "      [--connect HOST[:PORT]] [--name NAME]                  ...as a client of a `gamut serve` server\n"
    "      [--host] [--port P] [--max-clients N]                  ...host a session and play in it (listen server)\n"
    "      [--server-key HEX] [--password P] [--insecure]         ...pin the server key / join a protected server\n"
    "      [--record F.vcapture] [--replay F.vcapture]            ...record a play session, or watch one replay\n"
    "  simulate <project> [--frames N] [--hold KEYS] [--save F]   run gameplay and scripts headless (no GPU)\n"
    "           [--record F.vcapture] [--replay F.vcapture]         ...record a session, or replay one and verify it\n"
    "           [--connect HOST[:PORT]]                           ...as a headless multiplayer client\n"
    "  test <project> [--filter TEXT] [--file F,...] [--fps N] [--junit F.xml] [--json] [--list] [--stop-on-failure] [--allow-script-errors]  run tests/*.test.luau and *.vcapture\n"
    "  profile-watch HOST[:PORT] [--seconds N] [--out F.json] [--password W]  print the live frame report of `run --profile-port`\n"
    "  face-listen [--port P] [--seconds N] [--out TAKE.csv] [--smooth]  record Live Link Face (iPhone) over UDP (ADR-1162)\n"
    "  serve <project> [--port P] [--max-clients N] [--frames N]  host a multiplayer session (dedicated server)\n"
    "        [--password P] [--key FILE] [--insecure]              ...encrypted by default; prints its public key\n"
    "  debug-adapter                                              Debug Adapter Protocol server on stdio (script debugging)\n"
    "  migrate <project> [--write]                                upgrade files written by an older Gamut (keeps originals)\n"
    "  compute <command> ...                                      remote/local GPU jobs: providers, submit, status, wait (docs/REMOTE_COMPUTE.md)\n"
    "  compare <reference> <test> [--heatmap PNG] [--json F] [--max-flip X] ...  perceptual image/sequence diff (FLIP, HDR-FLIP, SSIM)\n"
    "  check <project>                                            validate scenes and script syntax\n"
    "  strings <project> [--write] [--no-speakers]                add dialogue #id keys to the default locale's table\n"
    "  strings-sheet <project> --export F | --import F [--locale L] [--write]  string tables <-> CSV, PO or XLIFF\n"
    "  plugins <project> [--load] [--new NAME]                    list, load or create native plugins\n"
    "  export <project> --out DIR [--name EXE] [--player PATH]    package a runnable game folder\n"
    "         [--sign-key FILE] [--no-compress] [--compression-level N]  ...sign / compress game.vpak\n"
    "         [--no-shader-cache]                                 ...skip precompiling shaders\n"
    "  pack keygen --out FILE | verify PAK [--key HEX] | list PAK  pack signing keys, verification, contents\n"
    "  world <project> --scene S --out DIR [--cell-size N]       split a scene into streamed world cells (.vworld)\n"
    "  hlod <project> <world.vworld> [--max-triangles N]          build HLOD proxies for a streamed world's cells\n"
    "  bake-lighting <project> [--scene S] [--samples N] [--density T] [--mark-static]  bake lightmaps for Static Lighting meshes\n"
    "  pathtrace <project> [--scene S] --out F.png|F.hdr [--samples N] [--width W --height H]  reference path-traced render\n"
    "  library providers|search|install|import-zip|list|remove|credits ...  Asset Store: CC0/CC BY content into a project\n"
    "  diagnose [project] --out FILE.zip [--no-logs] [--keep-paths] ...  bundle crash reports, logs and checks\n"
    "  prefab <project> <model> --out P.vprefab [--name N] [--clip C] [--character]  a prefab of an imported model\n"
    "  groom-import <file.abc> --out G.vgroom [--scale S] [--segments N] [--strands-per-guide N] [--name NAME]  an Alembic groom as .vgroom\n"
    "  groom-fit <G.vgroom> --source A.obj --target B.obj --out F.vgroom [--landmarks L.json] [--scale S]  a groom fitted to another head\n"
    "  terrain <project> --out T.vterrain [--resolution N] [--size x,y,z] [--heightmap F | --flat H | noise options] [--ops OPS.json] [--no-paint]  a terrain\n"
    "  character-check <model|mannequin_m> [--json] [--any-joints] check a model can stand in for a starter character\n"
    "  body [params.txt] --out BODY.glb [--preset P] [--set id=v,...] [--sex S] [--height CM] [--pose P] [--expression E] [--list]  Gamut Anatomy body (ADR-0600)\n"
    "  human [file.mhm] --out MODEL.gltf [--height M] [--gender G] [--no-eyes] [--no-clips]  MIMIC human from MakeHuman sliders (ADR-0425)\n"
    "  skeleton <model|mannequin_m|quadruped|mech> [--migration F]... [--json]  bones, roles, weights; apply/check skeleton migrations\n"
    "  photo <image> --out MODEL.glb [--resolution N] [--width M] [--inflation X] [--detail M] [--unlit] ...  3D model from one photo\n"
    "  sprites pack <folder> --out ATLAS.png | import <export.json> --out SHEET.vsheet [--project P]  packed sprite atlases\n"
    "  tilemap import <map.tmj> --project P [--out PREFAB.vprefab] [--ppu N]  Tiled map -> tile sets + tilemap prefab\n"
    "  merge <base> <ours> <theirs> [--output F] [--prefer ours|theirs] [--report F.json]  three-way merge of scenes and JSON assets\n"
    "  ci <project> [--provider github|gitlab] [--engine-ref REF] [--frames N] [--no-export] [--force] [--print]  write a CI workflow\n"
    "  find <project> <text> [--regex] [--case] [--word] [--include *.luau,...] [--json]  search the project's text files\n"
    "       [--replace TEXT [--write]]                            ...replace every match (a preview without --write)\n"
    "  size <project> [--top N] [--unused] [--import] [--json]  what each asset adds to an export; unused assets\n"
    "  lock <project> [path] [--unlock] [--force] [--json]  list, take or release Git LFS file locks\n"
    "  merge install [project]                                    use `gamut merge` as git's merge driver for Gamut files\n"
    "  script-api [--out FILE] [--write DIR] [--check DIR]        print, freeze or check the versioned Luau API\n"
    "  version                                                    print the engine version\n"
    "\n"
    "Run `gamut <command> --help` for command options. The editor is `gamut_editor`.\n";

int error(const std::string& message) {
    std::fprintf(stderr, "gamut: %s\n", message.c_str());
    return 1;
}

// A float option, or nullopt when it is set but is not one finite number. std::stof threw on bad
// text and nothing caught it, so `--sex abc` aborted the program (ADR-1396).
std::optional<float> float_option(const cli::Parser& p, std::string_view name) {
    const double v = p.get_number(name, std::numeric_limits<double>::quiet_NaN());
    if (!std::isfinite(v) || std::fabs(v) > static_cast<double>(std::numeric_limits<float>::max())) return std::nullopt;
    return static_cast<float>(v);
}

std::vector<std::string> rest(int argc, char** argv) {
    std::vector<std::string> v;
    for (int i = 2; i < argc; ++i) v.emplace_back(argv[i]);
    return v;
}

bool wants_help(const std::vector<std::string>& a) {
    for (const auto& s : a)
        if (s == "--help" || s == "-h") return true;
    return false;
}

int cmd_new(const std::vector<std::string>& a) {
    cli::Parser p("gamut new", "Create a project from a template");
    p.positional("folder", "new project folder", true)
        .option("template", "empty (3D) or empty2d", "empty")
        .option("name", "project name (default: folder name)")
        .option("character", "starter character for 3d/multiplayer: mannequin_m or none", "mannequin_m")
        .option("helmet", "player character's head: auto (the character's own default), on or off", "auto")
        .flag("no-bake", "do not bake the template's static lighting (gamut bake-lighting can do it later)");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    const fs::Path dir = p.get("folder");
    const std::string name = p.has("name") ? p.get("name") : dir.filename().string();
    project::TemplateOptions options;
    options.character = p.get("character");
    options.helmet = p.get("helmet");
    if (!project::parse_character_helmet(options.helmet)) return error("--helmet must be auto, on or off");
    auto proj = project::Project::create(dir, name, p.get("template"), options);
    if (!proj) return error(proj.error().message);
    std::printf("Created %s project '%s' in %s\n", p.get("template").c_str(), name.c_str(), proj->root().string().c_str());
    if (!p.has("no-bake")) {
        // 3D templates ship with baked static lighting and light probes (ADR-0134).
        jobs::JobSystem workers(0);
        auto baked = player::bake_template_lighting(*proj, &workers);
        if (!baked) std::fprintf(stderr, "gamut: warning: baking the template's lighting failed: %s\n", baked.error().message.c_str());
        else if (*baked) std::printf("Baked static lighting (gamut bake-lighting re-bakes it after you change the scene)\n");
    }
    std::printf("Open it with: gamut_editor \"%s\"   or run it with: gamut run \"%s\"\n", proj->root().string().c_str(),
                proj->root().string().c_str());
    return 0;
}

// The versioned script API (ADR-0155): print it, write the snapshot of this version into a
// folder, or check a folder of snapshots against the live bindings and each other.
int cmd_script_api(const std::vector<std::string>& a) {
    cli::Parser p("gamut script-api", "Print, freeze or check the versioned Luau scripting API");
    p.option("out", "write the API description (JSON) to FILE instead of stdout")
        .option("write", "write gamut_script_api_<version>.json into DIR (freezes this version)")
        .option("check", "verify DIR's snapshots: newest equals this build, each step follows the rules")
        .option("luau-defs", "write a Luau definition file for luau-lsp / luau-analyze to FILE; given a project folder, write its gamut.d.luau and VS Code settings");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    auto api = script::describe_api();
    if (!api) return error(api.error().message);
    const std::string text = json::stringify(*api, true) + "\n";
    if (const std::string dir = p.get("write"); !dir.empty()) {
        const fs::Path file = fs::Path(dir) / script::snapshot_file_name(script::kScriptApiVersion);
        if (auto st = fs::write_text_atomic(file, text); !st) return error(st.error().message);
        std::printf("wrote %s\n", file.string().c_str());
    }
    if (const std::string defs = p.get("luau-defs"); !defs.empty()) {
        std::error_code ec;
        if (std::filesystem::is_directory(defs, ec)) { // a project: gamut.d.luau plus VS Code settings
            if (auto st = project::write_script_editor_support(defs); !st) return error(st.error().message);
            std::printf("wrote %s\n", (fs::Path(defs) / std::string(project::kLuauDefinitionsFile)).string().c_str());
        } else {
            auto text_defs = script::luau_definitions(*api);
            if (!text_defs) return error(text_defs.error().message);
            if (auto st = fs::write_text_atomic(defs, *text_defs); !st) return error(st.error().message);
            std::printf("wrote %s\n", defs.c_str());
        }
    }
    if (const std::string dir = p.get("check"); !dir.empty()) {
        auto st = script::check_snapshot_folder(dir, *api);
        if (!st) return error(st.error().message);
        std::printf("script API %s matches %s\n", script::to_string(script::kScriptApiVersion).c_str(), dir.c_str());
    }
    if (const std::string out = p.get("out"); !out.empty()) {
        if (auto st = fs::write_text_atomic(out, text); !st) return error(st.error().message);
    } else if (p.get("write").empty() && p.get("check").empty() && p.get("luau-defs").empty()) {
        std::printf("%s", text.c_str());
    }
    return 0;
}

// Skeleton inspection and migration check (docs/ANIMATION.md#extending-skeletons, ADR-0206):
// prints the bone tree with roles, skin joints and weighted vertex counts; --migration applies
// migration files in order and reports compatibility with the original; --deformation compares
// linear and dual quaternion skinning of the largest skinned mesh under a twisted-limb pose.
int cmd_skeleton(const std::vector<std::string>& a) {
    cli::Parser p("gamut skeleton", "Inspect a model's skeleton and check skeleton migrations");
    p.positional("model", "a .glb, .gltf or .fbx file, the starter character id (mannequin_m) or a reference rig (quadruped, mech)", true)
        .option("migration", "a gamut.skeleton_migration JSON file to apply (repeat in order: comma-separated)")
        .option("write", "also write the JSON report to this file")
        .flag("deformation", "measure LBS against DQS on a twisted, bent limb")
        .option("corrective", "bake a corrective shape: joint:axis:degrees[:start] (axis x, y = twist, or z)")
        .flag("json", "print the report as JSON");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    const std::string what = p.get("model");
    assets::ModelImportSettings settings;
    settings.import_textures = false;
    settings.lods = 0;
    Result<assets::CookedModel> model = make_error(ErrorCode::NotFound, "");
    assets::ReferenceRig reference{};
    if (const auto* starter = project::find_starter_character(what)) {
        model = assets::import_gltf_memory(project::starter_character_glb(*starter), std::string(starter->model_path), settings);
    } else if (assets::parse_reference_rig(what, reference)) {
        model = assets::make_reference_rig(reference); // ADR-0207 reference creature / mech
    } else {
        const fs::Path path(what);
        std::string ext = path.extension().string();
        std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (!std::filesystem::exists(path)) return error(std::format("'{}' is neither a file nor a starter character id", what));
        const fs::Path sandbox = std::filesystem::absolute(path).parent_path();
        if (ext == ".fbx" || ext == ".obj") model = assets::import_fbx(path, settings, sandbox);
        else if (ext == ".blend") model = assets::import_blend(path, settings); // ADR-1157
        else model = assets::import_gltf(path, settings, sandbox);
    }
    if (!model) return error(model.error().message);
    if (model->skins.empty()) return error(std::format("{}: the model has no skin", what));
    const assets::CookedModel original = *model;
    json::Value doc = json::Value::object();
    doc.set("model", what);
    bool failed = false;
    std::string text;
    if (!p.get("migration").empty()) {
        std::string list = p.get("migration");
        json::Value applied = json::Value::array();
        for (std::size_t start = 0; start <= list.size();) {
            const std::size_t comma = std::min(list.find(',', start), list.size());
            const std::string file = list.substr(start, comma - start);
            start = comma + 1;
            if (file.empty()) continue;
            auto txt = fs::read_text(fs::Path(file), 16u << 20);
            if (!txt) return error(std::format("{}: {}", file, txt.error().message));
            auto mig = assets::parse_skeleton_migration(*txt);
            if (!mig) return error(std::format("{}: {}", file, mig.error().message));
            auto r = assets::apply_skeleton_migration(*model, *mig);
            if (!r) return error(std::format("{}: {}", file, r.error().message));
            text += std::format("applied {} ({} v{} -> v{}): +{} bones, -{} bones, {} renamed, {} reparented, {} vertices reweighted, "
                                "{} left alone (4 influences)\n",
                                file, mig->profile, mig->from_version, mig->to_version, r->added.size(), r->removed.size(),
                                r->renamed.size(), r->reparented.size(), r->vertices_reweighted, r->vertices_full);
            for (const auto& w : r->warnings) text += "  warning " + w + "\n";
            applied.push(file);
        }
        doc.set("migrations", std::move(applied));
        const assets::SkeletonCompatibility c = assets::check_skeleton_compatibility(original, *model);
        failed = !c.ok();
        json::Value issues = json::Value::array();
        using Sev = assets::SkeletonCompatibilityIssue::Severity;
        for (const auto& i : c.issues) {
            const char* sev = i.severity == Sev::Error ? "error" : i.severity == Sev::Warning ? "warning" : "info";
            if (i.severity != Sev::Info) text += std::format("  {} [{}] {}\n", sev, i.bone, i.message);
            json::Value v = json::Value::object();
            v.set("severity", sev);
            v.set("bone", i.bone);
            v.set("message", i.message);
            issues.push(std::move(v));
        }
        text += std::format("compatibility: {} preserved, {} added, {} missing: {}\n", c.preserved_bones, c.added_bones,
                            c.missing_bones, failed ? "BROKEN" : "OK");
        doc.set("compatible", !failed);
        doc.set("issues", std::move(issues));
    }
    const assets::SkeletonInfo info = assets::describe_skeleton(*model);
    text += std::format("{}: {} bones, {} joints, {} sockets, {} helpers, depth {}, {} unweighted joints, layout {:016x}\n", what,
                        info.bones.size(), info.joints, info.sockets, info.helpers, info.max_depth, info.unweighted_joints,
                        info.layout_hash);
    json::Value bones = json::Value::array();
    for (const assets::SkeletonBone& b : info.bones) {
        text += std::format("  {:{}}{}  [{}]{}{}{}\n", "", static_cast<int>(b.depth) * 2, b.name, assets::bone_roles_string(b.roles),
                            b.joint >= 0 ? std::format(" joint {}", b.joint) : std::string(" helper"),
                            b.joint >= 0 ? std::format(", {} verts", b.weighted_vertices) : std::string(),
                            b.animated ? ", animated" : "");
        json::Value v = json::Value::object();
        v.set("name", b.name);
        v.set("parent", b.parent_node >= 0 ? json::Value(model->nodes[static_cast<std::size_t>(b.parent_node)].name) : json::Value());
        v.set("joint", static_cast<double>(b.joint));
        v.set("roles", assets::bone_roles_string(b.roles));
        v.set("weighted_vertices", static_cast<double>(b.weighted_vertices));
        v.set("length", static_cast<double>(b.length));
        v.set("animated", b.animated);
        bones.push(std::move(v));
    }
    doc.set("layout_hash", std::format("{:016x}", info.layout_hash));
    doc.set("joints", static_cast<double>(info.joints));
    doc.set("sockets", static_cast<double>(info.sockets));
    doc.set("bones", std::move(bones));
    if (p.has("deformation")) {
        // Roll and bend the first arm (or any limb) joint with a parent and a child.
        const assets::SkeletonBone* limb = nullptr;
        for (const auto& b : info.bones)
            if (b.joint >= 0 && b.weighted_vertices > 0 && b.length > 0 && (b.roles & (assets::kBoneArm | assets::kBoneLeg)) &&
                !(b.roles & assets::kBoneTwist) && b.depth > 2 && (!limb || b.weighted_vertices > limb->weighted_vertices))
                limb = &b;
        if (limb) {
            const std::pair<std::uint32_t, math::Quat> pose[1] = {
                {static_cast<std::uint32_t>(limb->node), math::Quat::axis_angle({0, 1, 0}, 2.6f) * math::Quat::axis_angle({1, 0, 0}, 2.0f)}};
            const auto rest = assets::pose_palette(*model, assets::pose_world(*model, nullptr, 0));
            const auto posed = assets::pose_palette(*model, assets::pose_world(*model, nullptr, 0, pose));
            json::Value d = json::Value::object();
            d.set("bone", limb->name);
            std::size_t c_lbs = 0, c_dqs = 0;
            for (const auto& mesh : model->meshes) {
                if (!mesh.data.skinned()) continue;
                std::vector<render::Vertex3D> v0, v1, v2;
                render::skin_vertices(mesh.data, rest, render::SkinningMethod::Linear, v0);
                render::skin_vertices(mesh.data, posed, render::SkinningMethod::Linear, v1);
                render::skin_vertices(mesh.data, posed, render::SkinningMethod::DualQuaternion, v2);
                c_lbs += render::measure_deformation(v0, v1, mesh.data.indices).collapsed_triangles;
                c_dqs += render::measure_deformation(v0, v2, mesh.data.indices).collapsed_triangles;
            }
            d.set("collapsed_triangles_linear", static_cast<double>(c_lbs));
            d.set("collapsed_triangles_dual_quaternion", static_cast<double>(c_dqs));
            doc.set("deformation", std::move(d));
            text += std::format("deformation ({} rolled 150 deg, bent 115 deg): collapsed triangles LBS {}, DQS {}\n", limb->name, c_lbs, c_dqs);
        }
    }
    if (!p.get("corrective").empty()) {
        // joint:axis:degrees[:start]; the joint name may itself contain dots but not colons.
        std::vector<std::string> f;
        for (std::size_t start = 0; start <= p.get("corrective").size();) {
            const std::string& spec = p.get("corrective");
            const std::size_t colon = std::min(spec.find(':', start), spec.size());
            f.push_back(spec.substr(start, colon - start));
            start = colon + 1;
        }
        if (f.size() < 3 || f.size() > 4 || f[1].size() != 1 || std::string_view("xyzXYZ").find(f[1][0]) == std::string_view::npos)
            return error("--corrective wants joint:axis:degrees[:start] with axis x, y or z");
        assets::CorrectiveSettings c;
        c.joint = f[0];
        const char ax = static_cast<char>(std::tolower(static_cast<unsigned char>(f[1][0])));
        c.axis = {ax == 'x' ? 1.0f : 0.0f, ax == 'y' ? 1.0f : 0.0f, ax == 'z' ? 1.0f : 0.0f};
        char* end = nullptr;
        c.degrees = std::strtof(f[2].c_str(), &end);
        if (end == f[2].c_str()) return error("--corrective: degrees is not a number");
        if (f.size() == 4) c.start_degrees = std::strtof(f[3].c_str(), nullptr);
        auto r = assets::add_corrective(*model, c);
        if (!r) return error(std::format("--corrective: {}", r.error().message));
        // Collapsed triangles at the full angle: LBS, LBS with the corrective, DQS.
        std::uint32_t node = 0;
        for (std::size_t n = 0; n < model->nodes.size(); ++n)
            if (model->nodes[n].name == c.joint) node = static_cast<std::uint32_t>(n);
        const math::Quat local = model->nodes[node].rotation * math::Quat::axis_angle(c.axis, c.degrees * 3.14159265f / 180.0f);
        const std::pair<std::uint32_t, math::Quat> pose[1] = {{node, local}};
        const auto rest = assets::pose_palette(*model, assets::pose_world(*model, nullptr, 0));
        const auto posed = assets::pose_palette(*model, assets::pose_world(*model, nullptr, 0, pose));
        std::size_t c_lbs = 0, c_fixed = 0, c_dqs = 0;
        std::vector<render::Vertex3D> base, v0, v1, v2, v3;
        std::vector<float> weights;
        for (const auto& mesh : model->meshes) {
            if (!mesh.data.skinned()) continue;
            const auto rot = [&](std::uint32_t n) { return n == node ? local : model->nodes[n].rotation; };
            (void)assets::corrective_mesh_weights(*model, model->skins[0], mesh.data, mesh.data.morph_weights, rot, weights);
            (void)render::apply_morphs(mesh.data, weights, base);
            render::skin_vertices(mesh.data, rest, render::SkinningMethod::Linear, v0);
            render::skin_vertices(mesh.data, posed, render::SkinningMethod::Linear, v1);
            render::skin_vertices(mesh.data, base, posed, render::SkinningMethod::Linear, v2);
            render::skin_vertices(mesh.data, posed, render::SkinningMethod::DualQuaternion, v3);
            c_lbs += render::measure_deformation(v0, v1, mesh.data.indices).collapsed_triangles;
            c_fixed += render::measure_deformation(v0, v2, mesh.data.indices).collapsed_triangles;
            c_dqs += render::measure_deformation(v0, v3, mesh.data.indices).collapsed_triangles;
        }
        json::Value d = json::Value::object();
        d.set("joint", c.joint);
        d.set("morph", r->morph);
        json::Value shapes = json::Value::array();
        for (const auto& m : r->morphs) shapes.push(m);
        d.set("shapes", std::move(shapes));
        d.set("meshes", static_cast<double>(r->meshes));
        d.set("vertices", static_cast<double>(r->vertices));
        d.set("max_offset", static_cast<double>(r->max_offset));
        d.set("max_residual", static_cast<double>(r->max_residual));
        d.set("collapsed_triangles_linear", static_cast<double>(c_lbs));
        d.set("collapsed_triangles_corrected", static_cast<double>(c_fixed));
        d.set("collapsed_triangles_dual_quaternion", static_cast<double>(c_dqs));
        doc.set("corrective", std::move(d));
        text += std::format("corrective {} ({} shapes): {} vertices on {} meshes, max offset {:.2f} cm, residual {:.4f} mm; "
                            "collapsed triangles at {:.0f} deg: LBS {}, LBS+corrective {}, DQS {} (corrective {} DQS)\n",
                            r->morph, r->morphs.size(), r->vertices, r->meshes, r->max_offset * 100.0f, r->max_residual * 1000.0f,
                            c.degrees, c_lbs, c_fixed, c_dqs, c_fixed <= c_dqs ? "matches" : "differs from");
    }
    if (!p.get("write").empty()) {
        if (auto st = fs::write_text_atomic(fs::Path(p.get("write")), json::stringify(doc, true)); !st) return error(st.error().message);
    }
    if (p.has("json")) std::printf("%s\n", json::stringify(doc, true).c_str());
    else std::printf("%s", text.c_str());
    return failed ? 1 : 0;
}

// MIMIC humans (ADR-0425): a MakeHuman / MPFB2 .mhm save (or the default human) becomes a skinned
// Gamut Humanoid with eyes, sockets and, by default, Mannequin M's clip library, written as glTF.
// Gamut Anatomy (ADR-0600): a skinned body on the starter skeleton from body sliders, with the
// starter clip library copied in by joint name.
int cmd_body(const std::vector<std::string>& a) {
    cli::Parser p("gamut body", "Generate a rigged body with Gamut Anatomy");
    p.positional("params", "a body parameter file (one 'id value' per line, 'preset <id>' allowed)", false)
        .option("out", "output .glb file")
        .option("name", "character name (node and material prefix)", "Body")
        .option("model", "base model: mannequin (sliders and presets) or mimic (MIMIC Human, docs/MIMIC.md)",
                "mannequin")
        .option("identity", "MIMIC Human identity components, e.g. body00=1.2,head03=-0.5 (see --list --model mimic)")
        .option("proportion",
                "MIMIC Human skeletal proportions in MHR units, e.g. uparms=0.5,r_hands=0.1 (see --list --model mimic)")
        .option("seed", "MIMIC Human: start from a random but plausible body with this seed (Generate)")
        .option("spread", "MIMIC Human: how far --seed strays from the mean, 0 .. 2", "1")
        .option("heritage", "MIMIC Human: a whole person from a heritage mix (ADR-0792), e.g. west_african=0.5,east_asian=0.5; "
                            "--seed picks the person, --sex 0 female .. 1 male, --spread the individual variation (see --list --model mimic)")
        .option("blend", "MIMIC Human: start from a weighted blend of .gbody designs (ADR-0794), e.g. a.gbody=0.7,b.gbody=0.3; "
                         "--features limits it (the first file is the base)")
        .option("parents", "MIMIC Human: a child of two .gbody designs (ADR-0794), e.g. mum.gbody,dad.gbody; --seed picks the child "
                           "(another seed is a sibling), --sex 0 daughter .. 1 son, --likeness 0 like the first .. 1 like the second")
        .option("likeness", "MIMIC Human --parents: 0 takes after the first parent .. 1 after the second", "0.5")
        .option("features", "MIMIC Human: the features --blend, --exaggerate and --reroll act on, e.g. nose,eyes,mouth (or face, all)",
                "all")
        .option("mirror", "MIMIC Human: symmetric (remove left-right differences) or flip (swap the sides) (ADR-0794)")
        .option("exaggerate", "MIMIC Human: caricature (> 1) or soften (0 .. 1) --features about the population mean, 0 .. 3")
        .option("reroll", "MIMIC Human: re-roll --features from random(SEED), optionally partly: SEED or SEED,AMOUNT (ADR-0794)")
        .option("save-design", "MIMIC Human: also write the design as .gbody text to this file")
        .option("conform", "MIMIC Human: fit the character to a triangle mesh in a .obj, .glb, .gltf, .fbx or .blend file (a scan, a sculpt or "
                           "another tool's character; any topology, units and orientation; ADR-2401). The design from the "
                           "other options is the starting point")
        .option("conform-region", "--conform: body (a whole body standing in A or T pose) or head (with or without neck)", "body")
        .option("conform-units", "--conform: mesh units per metre (1 metres, 100 centimetres, 1000 millimetres); 0 = guess "
                                 "from the mesh's size", "0")
        .option("conform-prior", "--conform: pull toward typical shapes, 0.01 .. 10 (lower fits closer, less plausibly)", "1")
        .flag("conform-pose", "--conform: the mesh may stand in any pose (fits joint rotations too, body region; the "
                              "character comes back in its rest pose; ADR-2405)")
        .flag("conform-residual", "--conform: then add per-vertex offsets for what the shape spaces cannot reach (stylised "
                                  "or non-human shapes, a scan's detail; saved in .gbody; ADR-2403)")
        .option("conform-smoothing", "--conform-residual: neighbour weight, 0.05 .. 20 (higher is smoother)", "0.3")
        .option("face-shape",
                "MIMIC Human face shapes, -1 .. 1, e.g. nose_width=0.5,chin_projection=-0.3 (see --list --model mimic)")
        .option("face-side", "MIMIC Human per-side face shapes, left minus right, -0.5 .. 0.5, e.g. eye_height=0.1 (the "
                             "face's left half takes face-shape + value, the right half minus it; ADR-0723, ADR-1363)")
        .option("detail", "MIMIC Human surface detail, -1 .. 1, e.g. glutes=0.5,cleavage=0.3 (see --list --model mimic; "
                          "ADR-1363)")
        .option("genitals", "MIMIC Human anatomical detail (ADR-0790, adults only, off by default), e.g. vulva=1,mons=0.2 "
                            "(see --list --model mimic; ADR-1363)")
        .option("gnm", "MIMIC Human: Google GNM head identity on the MIMIC head, -20 .. 20 standard deviations, e.g. "
                       "head_000=2,head_003=-1 (see --list --model mimic; ADR-1361)")
        .option("expressions", "MIMIC Human: where the face's expression shapes come from, mhr (default) or gnm (Google GNM's "
                               "FACS shapes on the MIMIC head; ADR-1362)")
        .option("brows",
                "MIMIC Human eyebrow groom, e.g. density=0.6,arch=0.5,thickness=1.2 (see --list --model mimic)")
        .option("brow-side", "MIMIC Human left-minus-right brow groom, e.g. arch=0.3,inner=-0.2 (thickness -0.2 .. 0.2, "
                             "the others -0.5 .. 0.5; ADR-1365)")
        .option("asymmetry", "MIMIC Human natural left-right asymmetry, 0 .. 2 (1 is a typical adult; ADR-0648), "
                             "optionally with a pattern seed: 1 or 1,42")
        .option("slider", "MIMIC Human creator sliders in their units, e.g. frame=0.5,waist=-4,index_length=0.3 (see "
                          "--list --model mimic)")
        .option("preset", "start from a preset (see --list)")
        .option("set", "comma-separated overrides, e.g. muscle=0.5,waist=-0.3")
        .option("sex", "0 female .. 1 male")
        .option("height", "height in centimetres")
        .option("age", "MIMIC: a child of this age, 4 .. 18 years, always clothed (ADR-2490); --height stays the adult's")
        .option("color", "skin base colour as r,g,b in 0..1", "0.80,0.66,0.56")
        .option("measure", "also write tape measurements (cm) as CSV to this file ('-' = stdout)")
        .option("pose", "show this pose in the file's joint nodes (see --list; 'custom' = the design file's pose lines; "
                        "the bind pose stays the rest pose)")
        .option("expression", "default face expression: a preset (see --list) or shape=weight,... (ARKit names)")
        .flag("no-face", "do not add the expression blend shapes")
        .option("textures", "MIMIC: bake skin/eye textures at this size (power of two, 256..8192; ADR-0613)")
        .option(
            "look",
            "MIMIC skin look for --textures, e.g. tone=0.6,warmth=0.4,flush=0.5,freckles=0.3,brows=0.7,pores=1,seed=3")
        .option("random-look",
                "MIMIC: a random appearance (skin, eyes, hair) with this seed (ADR-0632); --look, --hair and "
                "--hair-color override parts of it")
        .option("hair", "MIMIC: grow scalp hair cards: crop, side_part, bob or long (ADR-0622)")
        .option("hair-color", "MIMIC hair colour as linear r,g,b in 0..1 (also the brows and lashes with --textures)")
        .option("hair-length", "MIMIC hair length scale, 0.3..2", "1")
        .option("beard", "MIMIC facial hair: moustache, goatee, chin_strap, short, full or long")
        .flag("face-joints", "MIMIC: add the 52 face joints and the 4-joint tongue chain (ADR-1122, ADR-1131)")
        .flag("face-detail", "MIMIC with --face-joints: also the 27 detail face joints, 79 in all (ADR-1135)")
        .option("groom", "MIMIC: also write the hair as a strand groom (.vgroom): scalp, brows, lashes and beard (ADR-1130)")
        .option("groom-density", "strands per cm^2 of scalp for --groom", "150")
        .option("body-hair", "MIMIC with --groom: also body hair, 0 none .. 1 very hairy (default from the body's sex; ADR-1910)")
        .flag("peach-fuzz", "MIMIC with --groom: also the face's vellus (peach fuzz) as strands (ADR-1910)")
        .flag("lods", "MIMIC: bake four LODs into the GLB as MSFT_lod (ADR-0620; about 2 s)")
        .flag("soft-tissue", "bake breast and buttock soft tissue onto jiggle joints in every clip (ADR-1752)")
        .option("physique", "soft-tissue response for --soft-tissue: amount=1,breast_firmness=0,glute_firmness=0,body_firmness=0,support=0 (ADR-1751)")
        .option("mocap", "retarget a BVH or FBX capture (RGB MoCap, Mixamo, Rokoko, SMPL, Unreal names) into a clip")
        .option("mocap-take", "FBX take (animation stack) for --mocap; empty = the first animated take")
        .option("face", "add a face capture: Live Link Face CSV, RGB MoCap face TXT or a GNM capture track (tools/anatomy/face_capture/gnm_capture.py)")
        .option("clip-name", "name of the --mocap / --face clip", "Capture")
        .option("mocap-fps", "resample the capture clip to this rate (0 = the file's)", "0")
        .option("mocap-yaw", "turn the capture about +Y by these degrees before retargeting", "0")
        .option("mocap-scale", "capture file units to metres (0 = guess: cm for large files)", "0")
        .option("face-offset", "seconds added to the clip time when sampling --face", "0")
        .flag("in-place", "remove the capture's horizontal root travel")
        .flag("no-ground", "keep the capture's vertical root height as recorded")
        .flag("mocap-feet", "pin planted feet in the capture with leg IK, so they stop sliding (ADR-1142)")
        .flag("mocap-root", "split a floor trajectory with heading off the capture's hips, for root_motion states (ADR-1161)")
        .flag("list", "print the presets, poses, expressions and sliders, then exit")
        .flag("no-clips", "do not copy the starter clip library")
        .flag("no-poses", "do not add the Pose_* clips")
        .flag("no-look", "MIMIC: ignore the design file's look lines (wear, hair, beard, accessories, makeup, pose, textures)")
        .option("pose-clip", "name of the single-key clip holding the design file's own pose (ADR-2415)", "Pose_Custom")
        .flag("wrinkles", "MIMIC with --textures: also bake the expression wrinkle maps Gamut blends at run time (ADR-1383)")
        .flag("runtime-correctives", "MIMIC: store the pose-corrective network for run-time evaluation in Gamut (ADR-1378)");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    const std::string base_model = p.get("model");
    if (base_model != "mannequin" && base_model != "mimic")
        return error(std::format("unknown model '{}' (mannequin or mimic)", base_model));
    std::string text;
    if (p.has("params")) {
        auto t = fs::read_text(fs::Path(p.get("params")));
        if (!t) return error(t.error().message);
        text = t.value();
    }
    // A MIMIC design file selects the MIMIC model by itself.
    const bool mimic_text = !text.empty() && anatomy::mimic::is_mimic_text(text);
    const bool mimic_model = base_model == "mimic" || mimic_text || p.has("conform");
    // --sex is a mannequin parameter, and for MIMIC the sex of a --parents child or a --heritage person.
    if (mimic_model && (p.has("set") || (p.has("sex") && !p.has("parents") && !p.has("heritage"))))
        return error("--set and --sex are mannequin options; MIMIC Human takes --slider, --identity, --proportion and --height "
                     "(--sex only with --parents or --heritage)");
    if (!mimic_model && p.has("age")) return error("--age is a MIMIC Human option (add --model mimic)");
    if (mimic_model && !text.empty() && !mimic_text) return error("this parameter file is a mannequin body (no 'model mimic' line)");
    if (!mimic_model && (p.has("identity") || p.has("proportion") || p.has("slider") || p.has("face-shape") || p.has("gnm") ||
                         p.has("face-side") || p.has("detail") || p.has("genitals") || p.has("brow-side") ||
                         p.has("expressions") || p.has("brows") || p.has("seed") || p.has("save-design") || p.has("asymmetry")))
        return error("--identity, --proportion, --slider, --face-shape, --face-side, --detail, --genitals, --brow-side, --gnm, --expressions, --brows, --asymmetry, --seed and --save-design "
                     "need --model mimic");
    if (p.has("list") && mimic_model) {
        std::printf("MIMIC Human identity components (raw, about unit variance; -3 .. 3 covers the population):\n ");
        for (const auto n : anatomy::mimic::identity_names()) std::printf(" %s", std::string(n).c_str());
        std::printf("\nMIMIC Human proportions (MHR units and limits; finger and foot lengths are negative-is-longer):\n");
        for (const auto& pr : anatomy::mimic::proportions())
            if (pr.max > pr.min) std::printf("  %-20s %6.2f .. %.2f\n", std::string(pr.name).c_str(), double(pr.min), double(pr.max));
        std::printf("MIMIC Human presets:\n");
        for (const auto& pr : anatomy::mimic::presets())
            std::printf("  %-18s %s\n", std::string(pr.id).c_str(), std::string(pr.label).c_str());
        std::printf("MIMIC Human heritages (--heritage name=weight,...; ADR-0792):\n");
        for (const auto& h : anatomy::mimic::heritages())
            std::printf("  %-22s %-9s %s\n", std::string(h.name).c_str(), std::string(h.region).c_str(), std::string(h.label).c_str());
        std::printf("MIMIC Human sliders (added to identity and proportions; positive is bigger or longer):\n");
        for (const auto& sl : anatomy::mimic::sliders())
            std::printf("  %-15s %-13s %6.2f .. %-6.2f %-3s %s\n", std::string(sl.name).c_str(), std::string(sl.group).c_str(), double(sl.min),
                        double(sl.max), std::string(sl.unit).c_str(), std::string(sl.label).c_str());
        std::printf("MIMIC Human face shapes (-1 .. 1; peak displacement at +1):\n");
        for (const auto& fs : anatomy::mimic::face_shapes())
            std::printf("  %-16s %-7s %4.1f mm  %s\n", std::string(fs.name).c_str(), std::string(fs.group).c_str(),
                        double(fs.mm), std::string(fs.label).c_str());
        {
            const auto& fit = anatomy::mimic::gnm_fit();
            std::printf("MIMIC Human GNM head identity (--gnm name=value, -20 .. 20; ADR-1361, ADR-2630; %.0f %% of the head matched "
                        "to GNM within %.1f mm RMS):\n ",
                        double(fit.coverage) * 100.0, double(fit.rms_mm));
            for (const auto& n : anatomy::mimic::gnm_identity_names()) std::printf(" %s", n.c_str());
            std::printf("\n");
        }
        std::printf("MIMIC Human surface detail (--detail name=value, -1 .. 1; ADR-1363):\n");
        for (const auto& dc : anatomy::mimic::detail_controls())
            std::printf("  %-16s %s%s\n", std::string(dc.name).c_str(), std::string(dc.label).c_str(),
                        dc.slider ? " (a slider also drives it)" : "");
        std::printf("MIMIC Human anatomical detail (--genitals name=value; ADR-0790, adults only):\n");
        for (const auto& gc : anatomy::mimic::genital_controls())
            std::printf("  %-16s %5.2f .. %-5.2f  %s\n", std::string(gc.name).c_str(), double(gc.min), double(gc.max),
                        std::string(gc.label).c_str());
        std::printf("MIMIC Human brow controls (--brows):\n");
        for (const auto& bc : anatomy::mimic::brow_controls())
            std::printf("  %-16s %5.2f .. %-5.2f (default %.2f)  %s\n", std::string(bc.name).c_str(), double(bc.min),
                        double(bc.max), double(bc.neutral), std::string(bc.label).c_str());
        std::printf("MIMIC Human per-side brow controls (--brow-side, left minus right; ADR-1365):\n");
        for (const auto& bc : anatomy::mimic::brow_side_controls())
            std::printf("  %-16s -%.2f .. %-5.2f  %s\n", std::string(bc.name).c_str(), double(bc.limit), double(bc.limit),
                        std::string(bc.label).c_str());
        std::printf("poses:\n");
        for (const auto& po : anatomy::poses()) std::printf("  %-18s %s\n", std::string(po.id).c_str(), std::string(po.label).c_str());
        std::printf("expressions:\n");
        for (const auto& e : anatomy::expression_presets()) std::printf("  %-18s %s\n", std::string(e.id).c_str(), std::string(e.label).c_str());
        return 0;
    }
    if (p.has("list")) {
        std::printf("presets:\n");
        for (const auto& pr : anatomy::presets()) std::printf("  %-18s %s\n", std::string(pr.id).c_str(), std::string(pr.label).c_str());
        std::printf("poses:\n");
        for (const auto& po : anatomy::poses())
            std::printf("  %-18s %-14s %s\n", std::string(po.id).c_str(), std::string(po.label).c_str(), std::string(po.description).c_str());
        std::printf("expressions:\n");
        for (const auto& e : anatomy::expression_presets())
            std::printf("  %-18s %s\n", std::string(e.id).c_str(), std::string(e.label).c_str());
        std::string shapes;
        for (const auto n : anatomy::expression_names()) shapes += (shapes.empty() ? "" : " ") + std::string(n);
        std::printf("expression shapes (for --expression name=weight):\n  %s\n", shapes.c_str());
        std::printf("sliders:\n");
        for (const auto& i : anatomy::parameters())
            std::printf("  %-14s %-7s %-22s %g .. %g (default %g)\n", std::string(i.id).c_str(), std::string(i.group).c_str(),
                        std::string(i.label).c_str(), double(i.min), double(i.max), double(i.neutral));
        return 0;
    }
    // Before the output check, so `body --mocap-feet` alone names the missing option.
    if (p.has("mocap-feet") && !p.has("mocap")) return error("--mocap-feet needs --mocap");
    if (p.has("mocap-root") && !p.has("mocap")) return error("--mocap-root needs --mocap");
    if (p.has("mocap-root") && p.has("in-place"))
        return error("--mocap-root and --in-place exclude each other: --in-place removes the travel --mocap-root extracts");
    if (!p.has("out") && !p.has("measure") && !p.has("groom") && !p.has("save-design"))
        return error("--out, --measure, --groom or --save-design is required\n" + p.help());
    anatomy::BodyParams params;
    if (p.has("preset") && !mimic_model) {
        const auto* pr = anatomy::find_preset(p.get("preset"));
        if (!pr) return error(std::format("unknown preset '{}' (see gamut body --list)", p.get("preset")));
        params = pr->params;
    }
    if (p.has("set")) {
        std::string list = p.get("set");
        std::ranges::replace(list, ',', '\n');
        std::ranges::replace(list, '=', ' ');
        text += "\n" + list;
    }
    if (!text.empty() && !mimic_model) {
        // Start from the chosen preset; the file and --set override it line by line.
        std::string full = anatomy::write_params(params) + "\n" + text;
        auto r = anatomy::parse_params(full);
        for (const auto& w : r.warnings) std::fprintf(stderr, "warning: %s\n", w.c_str());
        params = r.params;
    }
    if (p.has("pose") && p.get("pose") != "custom") { // custom: the design file's pose lines, checked below (ADR-2415)
        bool known = false;
        for (const auto& po : anatomy::poses()) known |= po.id == p.get("pose");
        if (!known) return error(std::format("unknown pose '{}' (see gamut body --list)", p.get("pose")));
    }
    std::vector<float> face_weights;
    if (p.has("expression")) {
        if (p.has("no-face")) return error("--expression needs the blend shapes (drop --no-face)");
        const std::string ex = p.get("expression");
        if (ex.find('=') == std::string::npos) {
            bool known = false;
            for (const auto& e : anatomy::expression_presets()) known |= e.id == ex;
            if (!known) return error(std::format("unknown expression '{}' (see gamut body --list)", ex));
            face_weights = anatomy::expression_weights(ex);
        } else {
            const auto names = anatomy::expression_names();
            face_weights.assign(names.size(), 0.0f);
            for (std::size_t at = 0; at <= ex.size();) {
                const std::size_t end = std::min(ex.find(',', at), ex.size());
                const std::string item = ex.substr(at, end - at);
                at = end + 1;
                if (item.empty()) continue;
                const std::size_t eq = item.find('=');
                const std::string key = item.substr(0, eq);
                const auto it = std::ranges::find(names, std::string_view(key));
                if (eq == std::string::npos || it == names.end())
                    return error(std::format("unknown expression shape '{}' (see gamut body --list)", key));
                char* stop = nullptr;
                const float v = std::strtof(item.c_str() + eq + 1, &stop);
                if (stop == item.c_str() + eq + 1 || *stop != 0 || !(v >= 0.0f && v <= 1.0f))
                    return error(std::format("expression weight for '{}' must be 0..1", key));
                face_weights[std::size_t(it - names.begin())] = v;
            }
        }
    }
    for (const char* n : {"sex", "height"})
        if (p.has(n) && !float_option(p, n)) return error(std::format("--{} must be a number", n));
    if (p.has("sex")) params.sex = *float_option(p, "sex");
    if (p.has("height")) params.height_cm = *float_option(p, "height");
    anatomy::mimic::Params mimic_params;
    std::optional<anatomy::mimic::Look> heritage_look; // --heritage: the person's appearance (ADR-0792)
    if (p.has("heritage") && !mimic_model) return error("--heritage needs --model mimic");
    anatomy::mimic::Design final_design; // the finished MIMIC design, for the file's look (ADR-2415)
    if (mimic_model) {
        // Design order: preset or --seed, then the design file, then the flags.
        anatomy::mimic::Design design;
        if (p.has("preset")) {
            const auto* pr = anatomy::mimic::find_preset(p.get("preset"));
            if (!pr) return error(std::format("unknown MIMIC preset '{}' (see gamut body --list --model mimic)", p.get("preset")));
            design = pr->design;
        }
        if (p.has("heritage")) {
            if (p.has("preset")) return error("--heritage and --preset both choose the starting body; use one");
            anatomy::mimic::HeritageMix mix;
            if (const std::string e = anatomy::mimic::parse_heritage(p.get("heritage"), mix); !e.empty())
                return error(std::format("--heritage: {} (see gamut body --list --model mimic)", e));
            char* stop = nullptr;
            if (p.has("seed")) {
                const std::string seed = p.get("seed");
                mix.seed = std::strtoull(seed.c_str(), &stop, 10);
                if (seed.empty() || *stop != 0) return error("--seed must be a whole number");
            }
            const std::string spread = p.get("spread");
            mix.variation = std::strtof(spread.c_str(), &stop);
            if (spread.empty() || *stop != 0 || !(mix.variation >= 0.0f && mix.variation <= 2.0f)) return error("--spread must be 0 .. 2");
            if (p.has("sex")) mix.sex = std::clamp(*float_option(p, "sex"), 0.0f, 1.0f) * 2.0f - 1.0f;
            design = anatomy::mimic::heritage_design(mix);
            heritage_look = anatomy::mimic::heritage_look(mix);
        } else if (p.has("blend") || p.has("parents")) {
            // Design tools (ADR-0794): the starting body is made from other designs.
            if (p.has("preset")) return error("--blend / --parents and --preset both choose the starting body; use one");
            if (p.has("blend") && p.has("parents")) return error("--blend and --parents both choose the starting body; use one");
            const auto load = [&](const std::string& path) -> std::optional<anatomy::mimic::Design> {
                auto t = fs::read_text(fs::Path(path));
                if (!t || !anatomy::mimic::is_mimic_text(t.value())) return std::nullopt;
                const auto r = anatomy::mimic::parse_text(t.value());
                for (const auto& w : r.warnings) std::fprintf(stderr, "warning: %s: %s\n", path.c_str(), w.c_str());
                return r.design;
            };
            anatomy::mimic::FeatureMask features = anatomy::mimic::kAllFeatures;
            if (const std::string e = anatomy::mimic::parse_features(p.get("features"), features); !e.empty())
                return error("--features: " + e);
            std::vector<anatomy::mimic::Design> designs;
            std::vector<float> weights;
            const std::string list = p.has("blend") ? p.get("blend") : p.get("parents");
            for (std::size_t at = 0; at <= list.size();) {
                const std::size_t end = std::min(list.find(',', at), list.size());
                std::string item = list.substr(at, end - at);
                at = end + 1;
                if (item.empty()) continue;
                float w = 1.0f;
                if (const std::size_t eq = item.rfind('='); p.has("blend") && eq != std::string::npos) {
                    char* stop = nullptr;
                    w = std::strtof(item.c_str() + eq + 1, &stop);
                    if (stop == item.c_str() + eq + 1 || *stop != 0 || !(w >= 0.0f)) return error(std::format("--blend: bad weight in '{}'", item));
                    item = item.substr(0, eq);
                }
                const auto d = load(item);
                if (!d) return error(std::format("'{}' is not a readable MIMIC .gbody design", item));
                designs.push_back(*d);
                weights.push_back(w);
            }
            if (p.has("blend")) {
                if (designs.empty()) return error("--blend needs at least one design");
                design = anatomy::mimic::blend(designs, weights, features);
            } else {
                if (designs.size() != 2) return error("--parents needs exactly two designs: a.gbody,b.gbody");
                anatomy::mimic::InheritOptions io;
                char* stop = nullptr;
                const std::string like = p.get("likeness");
                const float l = std::strtof(like.c_str(), &stop);
                if (like.empty() || *stop != 0 || !(l >= 0.0f && l <= 1.0f)) return error("--likeness must be 0 .. 1");
                io.likeness = l * 2.0f - 1.0f;
                const std::string spread = p.get("spread");
                io.variation = std::strtof(spread.c_str(), &stop);
                if (spread.empty() || *stop != 0 || !(io.variation >= 0.0f && io.variation <= 2.0f)) return error("--spread must be 0 .. 2");
                if (p.has("sex")) io.sex = std::clamp(*float_option(p, "sex"), 0.0f, 1.0f) * 2.0f - 1.0f;
                std::uint64_t seed = 1;
                if (p.has("seed")) {
                    const std::string sd = p.get("seed");
                    seed = std::strtoull(sd.c_str(), &stop, 10);
                    if (sd.empty() || *stop != 0) return error("--seed must be a whole number");
                }
                design = anatomy::mimic::inherit(designs[0], designs[1], seed, io);
            }
        } else if (p.has("seed")) {
            if (p.has("preset")) return error("--seed and --preset both choose the starting body; use one");
            char* stop = nullptr;
            const std::string seed = p.get("seed"), spread = p.get("spread");
            const unsigned long long n = std::strtoull(seed.c_str(), &stop, 10);
            if (seed.empty() || *stop != 0) return error("--seed must be a whole number");
            const float k = std::strtof(spread.c_str(), &stop);
            if (spread.empty() || *stop != 0 || !(k >= 0.0f && k <= 2.0f)) return error("--spread must be 0 .. 2");
            design = anatomy::mimic::random(std::uint64_t(n), k);
        }
        if (!text.empty()) {
            const auto r = anatomy::mimic::parse_text(text);
            for (const auto& w : r.warnings) std::fprintf(stderr, "warning: %s\n", w.c_str());
            // The file's values override the preset or seed; zero values in the file are absent.
            const anatomy::mimic::Design& f = r.design;
            for (std::size_t i = 0; i < f.raw.identity.size(); ++i)
                if (f.raw.identity[i] != 0.0f) design.raw.identity[i] = f.raw.identity[i];
            for (std::size_t i = 0; i < f.raw.proportions.size(); ++i)
                if (f.raw.proportions[i] != 0.0f) design.raw.proportions[i] = f.raw.proportions[i];
            for (std::size_t i = 0; i < f.raw.girth.size(); ++i)
                if (f.raw.girth[i] != 0.0f) design.raw.girth[i] = f.raw.girth[i];
            for (std::size_t i = 0; i < f.raw.girth_side.size(); ++i)
                if (f.raw.girth_side[i] != 0.0f) design.raw.girth_side[i] = f.raw.girth_side[i];
            for (std::size_t i = 0; i < f.raw.face.size(); ++i)
                if (f.raw.face[i] != 0.0f) design.raw.face[i] = f.raw.face[i];
            for (std::size_t i = 0; i < f.raw.face_side.size(); ++i)
                if (f.raw.face_side[i] != 0.0f) design.raw.face_side[i] = f.raw.face_side[i];
            for (std::size_t i = 0; i < f.raw.gnm.size(); ++i)
                if (f.raw.gnm[i] != 0.0f) design.raw.gnm[i] = f.raw.gnm[i];
            if (f.raw.facs_source != anatomy::mimic::FacsSource::Mhr) design.raw.facs_source = f.raw.facs_source;
            for (const auto& bc : anatomy::mimic::brow_controls())
                if (f.raw.brows.*bc.field != bc.neutral) design.raw.brows.*bc.field = f.raw.brows.*bc.field;
            for (std::size_t i = 0; i < f.sliders.value.size(); ++i)
                if (f.sliders.value[i] != 0.0f) design.sliders.value[i] = f.sliders.value[i];
            if (f.raw.height_cm != 0.0f) design.raw.height_cm = f.raw.height_cm;
        }
        mimic_params = design.raw;
        if (p.has("height")) {
            mimic_params.height_cm = params.height_cm;
            if (!(mimic_params.height_cm >= 120.0f && mimic_params.height_cm <= 240.0f))
                return error("--height must be 120 .. 240 cm");
        }
        // "name=value,..." against a name list; values limited to [lo, hi].
        const auto parse = [&](std::string_view flag, const auto& names, const auto& name_of, auto&& assign) -> std::optional<std::string> {
            const std::string list = p.has(std::string(flag)) ? p.get(std::string(flag)) : std::string{};
            for (std::size_t at = 0; at <= list.size();) {
                const std::size_t end = std::min(list.find(',', at), list.size());
                const std::string item = list.substr(at, end - at);
                at = end + 1;
                if (item.empty()) continue;
                const std::size_t eq = item.find('=');
                const std::string key = item.substr(0, eq);
                std::size_t idx = names.size();
                for (std::size_t i = 0; i < names.size(); ++i)
                    if (name_of(names[i]) == key) idx = i;
                if (eq == std::string::npos || idx == names.size())
                    return std::format("unknown --{} name '{}' (see gamut body --list --model mimic)", flag, key);
                char* stop = nullptr;
                const float v = std::strtof(item.c_str() + eq + 1, &stop);
                if (stop == item.c_str() + eq + 1 || *stop != 0 || !std::isfinite(v))
                    return std::format("--{} value for '{}' is not a number", flag, key);
                if (auto e = assign(idx, key, v)) return e;
            }
            return std::nullopt;
        };
        if (auto e = parse("identity", anatomy::mimic::identity_names(), [](std::string_view n) { return n; },
                           [&](std::size_t i, const std::string& key, float v) -> std::optional<std::string> {
                               if (!(v >= -5.0f && v <= 5.0f)) return std::format("identity value for '{}' must be -5 .. 5", key);
                               mimic_params.identity[i] = v;
                               return std::nullopt;
                           }))
            return error(*e);
        if (auto e = parse("proportion", anatomy::mimic::proportions(), [](const anatomy::mimic::ProportionInfo& n) { return n.name; },
                           [&](std::size_t i, const std::string& key, float v) -> std::optional<std::string> {
                               const auto& pr = anatomy::mimic::proportions()[i];
                               if (!(v >= pr.min && v <= pr.max))
                                   return std::format("proportion '{}' must be {} .. {} (its validated range)", key, pr.min, pr.max);
                               mimic_params.proportions[i] = v;
                               return std::nullopt;
                           }))
            return error(*e);
        if (auto e = parse(
                "face-shape", anatomy::mimic::face_shapes(),
                [](const anatomy::mimic::FaceShapeInfo& n) { return n.name; },
                [&](std::size_t i, const std::string& key, float v) -> std::optional<std::string> {
                    if (!(v >= -1.0f && v <= 1.0f)) return std::format("face shape '{}' must be -1 .. 1", key);
                    mimic_params.face[i] = v;
                    return std::nullopt;
                }))
            return error(*e);
        if (auto e = parse(
                "face-side", anatomy::mimic::face_shapes(),
                [](const anatomy::mimic::FaceShapeInfo& n) { return n.name; },
                [&](std::size_t i, const std::string& key, float v) -> std::optional<std::string> {
                    if (!(v >= -0.5f && v <= 0.5f)) return std::format("face side '{}' must be -0.5 .. 0.5", key);
                    mimic_params.face_side[i] = v;
                    return std::nullopt;
                }))
            return error(*e);
        if (auto e = parse(
                "detail", anatomy::mimic::detail_controls(),
                [](const anatomy::mimic::DetailControlInfo& n) { return n.name; },
                [&](std::size_t i, const std::string& key, float v) -> std::optional<std::string> {
                    if (!(v >= -1.0f && v <= 1.0f)) return std::format("detail '{}' must be -1 .. 1", key);
                    mimic_params.detail.*anatomy::mimic::detail_controls()[i].field = v;
                    return std::nullopt;
                }))
            return error(*e);
        if (auto e = parse(
                "genitals", anatomy::mimic::genital_controls(),
                [](const anatomy::mimic::GenitalControlInfo& n) { return n.name; },
                [&](std::size_t i, const std::string& key, float v) -> std::optional<std::string> {
                    const auto& gc = anatomy::mimic::genital_controls()[i];
                    if (!(v >= gc.min && v <= gc.max)) return std::format("genitals '{}' must be {} .. {}", key, gc.min, gc.max);
                    mimic_params.genitals.*gc.field = v;
                    return std::nullopt;
                }))
            return error(*e);
        if (auto e = parse("gnm", anatomy::mimic::gnm_identity_names(), [](const std::string& n) { return std::string_view(n); },
                           [&](std::size_t i, const std::string& key, float v) -> std::optional<std::string> {
                               if (!(v >= -anatomy::mimic::kGnmLimit && v <= anatomy::mimic::kGnmLimit))
                                   return std::format("GNM value for '{}' must be -{} .. {}", key, anatomy::mimic::kGnmLimit, anatomy::mimic::kGnmLimit);
                               if (i < mimic_params.gnm.size()) mimic_params.gnm[i] = v;
                               return std::nullopt;
                           }))
            return error(*e);
        if (p.has("expressions")) {
            const std::string src = p.get("expressions");
            if (src == "gnm") mimic_params.facs_source = anatomy::mimic::FacsSource::Gnm;
            else if (src == "mhr") mimic_params.facs_source = anatomy::mimic::FacsSource::Mhr;
            else return error(std::format("--expressions is mhr or gnm, not '{}'", src));
        }
        if (auto e = parse(
                "brows", anatomy::mimic::brow_controls(),
                [](const anatomy::mimic::BrowControlInfo& n) { return n.name; },
                [&](std::size_t i, const std::string& key, float v) -> std::optional<std::string> {
                    const auto& bc = anatomy::mimic::brow_controls()[i];
                    if (!(v >= bc.min && v <= bc.max))
                        return std::format("brow '{}' must be {} .. {}", key, bc.min, bc.max);
                    mimic_params.brows.*bc.field = v;
                    return std::nullopt;
                }))
            return error(*e);
        if (auto e = parse(
                "brow-side", anatomy::mimic::brow_side_controls(),
                [](const anatomy::mimic::BrowSideControlInfo& n) { return n.name; },
                [&](std::size_t i, const std::string& key, float v) -> std::optional<std::string> {
                    const auto& bc = anatomy::mimic::brow_side_controls()[i];
                    if (!(v >= -bc.limit && v <= bc.limit)) return std::format("brow side '{}' must be -{} .. {}", key, bc.limit, bc.limit);
                    mimic_params.brow_side.*bc.field = v;
                    return std::nullopt;
                }))
            return error(*e);
        anatomy::mimic::Sliders sliders = design.sliders;
        if (auto e = parse("slider", anatomy::mimic::sliders(), [](const anatomy::mimic::SliderInfo& n) { return n.name; },
                           [&](std::size_t i, const std::string& key, float v) -> std::optional<std::string> {
                               const auto& sl = anatomy::mimic::sliders()[i];
                               if (!(v >= sl.min && v <= sl.max)) return std::format("slider '{}' must be {} .. {} {}", key, sl.min, sl.max, sl.unit);
                               sliders.value[i] = v;
                               return std::nullopt;
                           }))
            return error(*e);
        if (p.has("asymmetry")) {
            const std::string asym = p.get("asymmetry");
            float strength = 0;
            unsigned long long seed = mimic_params.asymmetry_seed;
            char* stop = nullptr;
            strength = std::strtof(asym.c_str(), &stop);
            if (stop == asym.c_str() || !(strength >= 0.0f && strength <= 2.0f))
                return error("--asymmetry needs a strength 0 .. 2, optionally followed by ,SEED");
            if (*stop == ',') {
                char* end = nullptr;
                seed = std::strtoull(stop + 1, &end, 10);
                if (end == stop + 1 || *end != 0 || seed > 0xFFFFFFFFull) return error("--asymmetry seed must be a whole number");
            } else if (*stop != 0) {
                return error("--asymmetry needs a strength 0 .. 2, optionally followed by ,SEED");
            }
            mimic_params.asymmetry = strength;
            mimic_params.asymmetry_seed = std::uint32_t(seed);
        }
        design.raw = mimic_params;
        design.sliders = sliders;
        // Design tools on the finished design (ADR-0794): mirror, then exaggerate, then re-roll.
        {
            anatomy::mimic::FeatureMask features = anatomy::mimic::kAllFeatures;
            if (const std::string e = anatomy::mimic::parse_features(p.get("features"), features); !e.empty())
                return error("--features: " + e);
            if (p.has("mirror")) {
                const std::string m = p.get("mirror");
                if (m == "symmetric") design = anatomy::mimic::mirror(design, anatomy::mimic::MirrorMode::Symmetric);
                else if (m == "flip") design = anatomy::mimic::mirror(design, anatomy::mimic::MirrorMode::Flip);
                else return error("--mirror must be symmetric or flip");
            }
            if (p.has("exaggerate")) {
                char* stop = nullptr;
                const std::string ex = p.get("exaggerate");
                const float k = std::strtof(ex.c_str(), &stop);
                if (ex.empty() || *stop != 0 || !(k >= 0.0f && k <= 3.0f)) return error("--exaggerate must be 0 .. 3");
                design = anatomy::mimic::exaggerate(design, k, features);
            }
            if (p.has("reroll")) {
                const std::string rr = p.get("reroll");
                char* stop = nullptr;
                const unsigned long long seed = std::strtoull(rr.c_str(), &stop, 10);
                float amount = 1.0f;
                if (stop == rr.c_str()) return error("--reroll needs SEED or SEED,AMOUNT");
                if (*stop == ',') {
                    char* end = nullptr;
                    amount = std::strtof(stop + 1, &end);
                    if (end == stop + 1 || *end != 0 || !(amount >= 0.0f && amount <= 1.0f)) return error("--reroll amount must be 0 .. 1");
                } else if (*stop != 0) {
                    return error("--reroll needs SEED or SEED,AMOUNT");
                }
                design = anatomy::mimic::randomize(design, std::uint64_t(seed), features, amount);
            }
        }
        if (p.has("conform")) {
            // Mesh conform (ADR-2401): the design so far is the start; the fit replaces its shape.
            const std::string file = p.get("conform");
            anatomy::mimic::ConformMesh mesh;
            std::string ext = fs::Path(file).extension().string();
            std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (ext != ".obj" && assets::model_triangles_supported(ext)) {
                // ADR-2404, ADR-2406: other formats through the asset importers, all meshes in the rest pose.
                Result<assets::ModelTriangles> tris = assets::load_model_triangles(fs::Path(file));
                if (!tris) return error(std::format("--conform: {}", tris.error().message));
                mesh.positions = std::move(tris->positions);
                mesh.indices = std::move(tris->indices);
            } else {
                auto obj = fs::read_text(fs::Path(file));
                if (!obj) return error(std::format("--conform: {}", obj.error().message));
                std::string why;
                if (!anatomy::mimic::read_obj(obj.value(), mesh, why)) return error(std::format("--conform {}: {}", file, why));
            }
            anatomy::mimic::ConformOptions co;
            const std::string region = p.get("conform-region");
            if (region == "body") co.region = anatomy::mimic::ConformRegion::Body;
            else if (region == "head") co.region = anatomy::mimic::ConformRegion::Head;
            else return error(std::format("--conform-region is body or head, not '{}'", region));
            char* stop = nullptr;
            const std::string units = p.get("conform-units"), prior = p.get("conform-prior");
            const float upm = std::strtof(units.c_str(), &stop);
            if (units.empty() || *stop != 0 || !(upm >= 0.0f && upm <= 1e6f)) return error("--conform-units must be 0 (guess) or a positive number");
            co.units_per_metre = upm > 0 ? upm : anatomy::mimic::guess_units_per_metre(mesh, co.region);
            co.prior = std::strtof(prior.c_str(), &stop);
            if (prior.empty() || *stop != 0 || !(co.prior >= 0.01f && co.prior <= 10.0f)) return error("--conform-prior must be 0.01 .. 10");
            co.residual = p.has("conform-residual");
            co.pose = p.has("conform-pose");
            const std::string smooth = p.get("conform-smoothing");
            co.residual_smoothing = std::strtof(smooth.c_str(), &stop);
            if (smooth.empty() || *stop != 0 || !(co.residual_smoothing >= 0.05f && co.residual_smoothing <= 20.0f))
                return error("--conform-smoothing must be 0.05 .. 20");
            const anatomy::mimic::ConformResult r = anatomy::mimic::conform(mesh, design.resolve(), co);
            if (!r.ok) return error(std::format("--conform {}: {}", file, r.error));
            std::printf("conformed %s: %zu triangles, %g units per metre%s, %.2f mm -> %.2f mm RMS in %.1f s\n", file.c_str(),
                        mesh.indices.size() / 3, double(co.units_per_metre), upm > 0 ? "" : " (guessed)", double(r.rms_start_mm),
                        double(r.rms_mm), r.milliseconds / 1000.0);
            for (const auto& st : r.stages)
                std::printf("  %-8s %4d variables  %.2f mm\n", std::string(st.name).c_str(), st.variables, double(st.rms_mm));
            if (co.region == anatomy::mimic::ConformRegion::Body) std::printf("  height %.1f cm\n", double(r.params.height_cm));
            design = anatomy::mimic::Design{r.params, {}};
        }
        if (p.has("save-design")) {
            if (auto st = fs::write_text_atomic(fs::Path(p.get("save-design")), anatomy::mimic::write_text(design)); !st)
                return error(st.error().message);
            if (!p.has("out") && !p.has("measure") && !p.has("groom")) {
                std::printf("wrote %s\n", p.get("save-design").c_str());
                return 0;
            }
        }
        if (p.has("age")) { // ADR-2490
            const float age = float_option(p, "age").value_or(-1.0f);
            if (!(age >= 4.0f && age <= 18.0f)) return error("--age must be 4 .. 18 years");
            design.raw.age_years = age >= 18.0f ? 0.0f : age;
        }
        mimic_params = design.resolve();
        final_design = design;
    }
    // The design file's look lines (ADR-2415): clothing, hair, beard, accessories, makeup, pose and
    // texture size, as the Character Creator shows them. --no-look keeps the body alone.
    std::optional<anatomy::mimic::Look> file_look;
    if (mimic_text && !p.has("no-look")) {
        anatomy::mimic::LookResult lr = anatomy::mimic::parse_look(text);
        for (const std::string& w : lr.warnings) std::fprintf(stderr, "warning: %s: %s\n", p.get("params").c_str(), w.c_str());
        if (lr.any) file_look = std::move(lr.look);
    }
    if ((p.has("textures") || p.has("look")) && !mimic_model) return error("--textures and --look need --model mimic");
    std::uint32_t texture_size = file_look ? file_look->texture_size : 0;
    if (p.has("textures")) texture_size = std::uint32_t(std::strtoul(p.get("textures").c_str(), nullptr, 10));
    if (p.has("textures") && texture_size == 0) return error("--textures needs a power of two in 256..8192");
    if (p.has("look") && texture_size == 0) return error("--look needs --textures");
    std::optional<std::array<float, 3>> hair_color;
    if (p.has("hair-color")) {
        std::array<float, 3> c{};
        if (std::sscanf(p.get("hair-color").c_str(), "%f,%f,%f", &c[0], &c[1], &c[2]) != 3) return error("--hair-color needs r,g,b");
        hair_color = c;
    }
    std::optional<anatomy::mimic::Look> random_look;
    std::optional<anatomy::mimic::HairOptions> groom_hair; // --groom: the hairstyle grown (ADR-1130)
    if (p.has("random-look")) {
        if (!mimic_model) return error("--random-look needs --model mimic");
        char* stop = nullptr;
        const std::string seed = p.get("random-look");
        const unsigned long long n = std::strtoull(seed.c_str(), &stop, 10);
        if (seed.empty() || *stop != 0) return error("--random-look must be a whole number");
        random_look = anatomy::mimic::random_look(std::uint64_t(n));
        if (!hair_color) hair_color = random_look->skin.hair_color;
    }
    if (!random_look && heritage_look) {
        random_look = heritage_look;
        if (!hair_color) hair_color = random_look->skin.hair_color;
    }
    anatomy::Body body;
    if (file_look) {
        // --random-look / --heritage replace the file's skin and hair; --hair, --hair-color and
        // --beard override their parts. Clothing, accessories and the pose stay the file's.
        anatomy::mimic::Look shown = *file_look;
        if (hair_color) shown.skin.hair_color = *hair_color;
        else hair_color = file_look->skin.hair_color;
        if (random_look || p.has("hair")) shown.hair_style = anatomy::mimic::HairStyle::None;
        if (p.has("beard")) shown.beard_style = anatomy::mimic::BeardStyle::None;
        shown.texture_size = 0; // the skin is baked below, with --look applied on top
        body = anatomy::mimic::generate(final_design, shown, true);
        if (shown.hair_style != anatomy::mimic::HairStyle::None) groom_hair = anatomy::mimic::look_hair_options(body, shown);
        std::printf("%s: look with %zu garments, hair %s, beard %s\n", p.get("params").c_str(), file_look->outfit.items.size(),
                    std::string(anatomy::mimic::hair_style_names()[std::size_t(file_look->hair_style)]).c_str(),
                    file_look->beard_style == anatomy::mimic::BeardStyle::None ? "none" : "yes");
    } else {
        body = mimic_model ? anatomy::mimic::generate(mimic_params) : anatomy::generate(params);
        // A child is always clothed (ADR-2490): with no look, the casual outfit.
        if (mimic_model && body.age_years > 0) (void)anatomy::mimic::dress(body, anatomy::mimic::outfit_preset("casual"));
    }
    if (random_look && !p.has("hair") && random_look->hair_style != anatomy::mimic::HairStyle::None) {
        anatomy::mimic::HairOptions hair;
        hair.style = random_look->hair_style;
        hair.length_scale = random_look->hair_length;
        hair.density = random_look->hair_density;
        hair.seed = random_look->hair_seed;
        hair.shape = random_look->hair; // the groom: parting, curl texture, grey (ADR-0638, ADR-0792)
        hair.color = *hair_color;
        if (!anatomy::mimic::add_hair(body, hair)) return error("could not grow hair on this body");
        groom_hair = hair;
    }
    if (p.has("hair")) {
        if (!mimic_model) return error("--hair needs --model mimic");
        anatomy::mimic::HairOptions hair;
        if (random_look) hair.density = random_look->hair_density, hair.seed = random_look->hair_seed;
        const auto names = anatomy::mimic::hair_style_names();
        const auto it = std::find(names.begin(), names.end(), p.get("hair"));
        if (it == names.end()) return error(std::format("unknown --hair style '{}' (crop, side_part, bob, long, none)", p.get("hair")));
        hair.style = anatomy::mimic::HairStyle(it - names.begin());
        hair.length_scale = std::strtof(p.get("hair-length").c_str(), nullptr);
        if (hair_color) hair.color = *hair_color;
        if (hair.style != anatomy::mimic::HairStyle::None && !anatomy::mimic::add_hair(body, hair)) return error("could not grow hair on this body");
        groom_hair = hair;
    }
    if (p.has("beard")) {
        if (!mimic_model) return error("--beard needs --model mimic");
        const auto names = anatomy::mimic::beard_style_names();
        const auto it = std::find(names.begin(), names.end(), p.get("beard"));
        if (it == names.end() || it == names.begin()) return error(std::format("unknown --beard style '{}'", p.get("beard")));
        anatomy::mimic::BeardOptions beard;
        beard.style = anatomy::mimic::BeardStyle(it - names.begin());
        if (!anatomy::mimic::add_beard(body, beard)) return error("could not grow a beard on this body");
    }
    if (p.has("face-joints")) {
        // Joint face rig after the cards so brows, lashes and beard follow the joints (ADR-1131).
        if (!mimic_model) return error("--face-joints needs --model mimic");
        anatomy::mimic::FaceJointOptions fo;
        fo.detail = p.has("face-detail");
        if (const auto fj = anatomy::mimic::add_face_joints(body, fo); !fj.ok()) return error(fj.error);
        if (const auto tj = anatomy::mimic::add_tongue_joints(body); !tj.ok()) return error(tj.error);
    }
    if (p.has("groom")) {
        // Strand hair for the engine (ADR-1130): the same hairstyle as strands on the rest body.
        if (!mimic_model) return error("--groom needs --model mimic");
        groom::Groom out;
        out.name = "mimic";
        if (groom_hair && groom_hair->style != anatomy::mimic::HairStyle::None) {
            groom::MimicGroomOptions go;
            go.strands_per_cm2 = std::strtof(p.get("groom-density").c_str(), nullptr);
            if (!(go.strands_per_cm2 > 0)) return error("--groom-density must be positive");
            auto scalp = groom::mimic_groom(body, *groom_hair, go);
            if (!scalp) return error(scalp.error().message);
            for (groom::Layer& l : scalp.value().groom.layers) out.layers.push_back(std::move(l));
        }
        if (auto face = groom::mimic_face_groom(body))
            for (groom::Layer& l : face.value().groom.layers) out.layers.push_back(std::move(l));
        if (p.has("body-hair") || p.has("peach-fuzz")) {
            groom::MimicBodyHairOptions bo = groom::MimicBodyHairOptions::for_body(body);
            if (p.has("body-hair")) {
                char* end = nullptr;
                const std::string v = p.get("body-hair");
                bo.amount = std::strtof(v.c_str(), &end);
                if (v.empty() || *end != '\0' || !(bo.amount >= 0 && bo.amount <= 1)) return error("--body-hair must be 0 .. 1");
            } else {
                bo.amount = 0;
            }
            if (!p.has("peach-fuzz")) bo.peach_fuzz = 0;
            auto bh = groom::mimic_body_groom(body, bo);
            if (!bh) return error(bh.error().message);
            for (groom::Layer& l : bh.value().groom.layers) out.layers.push_back(std::move(l));
        }
        if (out.layers.empty()) return error("--groom: this body has no hair, brows, lashes or beard");
        const groom::GroomStats gs = groom::stats(out);
        if (auto st = fs::write_safely(fs::Path(p.get("groom")), json::stringify(groom::to_json(out), false)); !st) return error(st.error().message);
        std::printf("%s: %u layers, %u guides, %u strands\n", p.get("groom").c_str(), gs.layers, gs.guides, gs.strands);
        if (!p.has("out") && !p.has("measure")) return 0;
    }
    if (texture_size != 0) {
        anatomy::mimic::SkinLook look = random_look ? random_look->skin : file_look ? file_look->skin : anatomy::mimic::SkinLook{};
        if (hair_color) look.hair_color = *hair_color;
        anatomy::mimic::BakeOptions bake;
        bake.skin_size = texture_size;
        bake.wrinkles = p.has("wrinkles") || (file_look && file_look->wrinkles);
        const std::string spec = p.has("look") ? p.get("look") : std::string{};
        std::size_t at = 0;
        while (at < spec.size()) {
            const std::size_t comma = std::min(spec.find(',', at), spec.size());
            const std::string kv = spec.substr(at, comma - at);
            const auto e = kv.find('=');
            const std::string key = kv.substr(0, e);
            const float v = e == std::string::npos ? 0.0f : std::strtof(kv.c_str() + e + 1, nullptr);
            if (key == "tone") look.tone = v;
            else if (key == "warmth") look.warmth = v;
            else if (key == "flush") look.flush = v;
            else if (key == "freckles") look.freckles = v;
            else if (key == "stubble")
                look.stubble = v;
            else if (key == "brows") look.brows = v;
            else if (key == "pores") look.pores = v;
            else if (key == "seed") look.seed = std::strtoull(kv.c_str() + e + 1, nullptr, 10);
            else return error(std::format("unknown --look key '{}'", key));
            at = comma + 1;
        }
        if (!anatomy::mimic::bake_materials(body, look, bake))
            return error("--textures needs a power of two in 256..8192");
    }
    // Soft tissue on jiggle joints (ADR-1752): rigged before the LODs so they carry the joints.
    anatomy::tissue::CharacterTissue soft_tissue;
    anatomy::tissue::JiggleRig jiggle;
    if (p.has("physique") && !p.has("soft-tissue")) return error("--physique needs --soft-tissue");
    if (p.has("soft-tissue")) {
        anatomy::tissue::Physique ph;
        const std::string spec = p.get("physique");
        std::size_t at = 0;
        while (at < spec.size()) {
            const std::size_t comma = std::min(spec.find(',', at), spec.size());
            const std::string item = spec.substr(at, comma - at);
            const std::size_t eq = item.find('=');
            if (eq == std::string::npos) return error(std::format("--physique: '{}' is not name=value", item));
            const std::string key = item.substr(0, eq);
            char* end = nullptr;
            const float v = std::strtof(item.c_str() + eq + 1, &end);
            if (end == item.c_str() + eq + 1) return error(std::format("--physique: '{}' needs a number", key));
            if (key == "amount") ph.amount = v;
            else if (key == "breast_firmness") ph.breast_firmness = v;
            else if (key == "glute_firmness") ph.glute_firmness = v;
            else if (key == "body_firmness") ph.body_firmness = v;
            else if (key == "support") ph.support = v;
            else return error(std::format("--physique: unknown control '{}'", key));
            at = comma + 1;
        }
        soft_tissue = anatomy::tissue::character_tissue(body, ph.clamped());
        jiggle = anatomy::tissue::rig_jiggle(body, soft_tissue);
        if (jiggle.joints.empty()) std::fprintf(stderr, "warning: --soft-tissue: no breast or buttock regions to rig\n");
    }
    if (p.has("lods")) {
        if (!mimic_model) return error("--lods needs --model mimic");
        // Keep the near levels within their error in every expression too (ADR-0745).
        const std::vector<anatomy::Expression> shapes = anatomy::expressions(body);
        anatomy::mimic::LodOptions lod_options;
        lod_options.shapes = shapes;
        anatomy::mimic::build_lods(body, lod_options);
    }
    for (const auto& issue : anatomy::validate(body)) std::fprintf(stderr, "warning: %s\n", issue.c_str());
    if (p.has("measure")) {
        const std::string csv = anatomy::measurements_csv(anatomy::measure(body));
        if (p.get("measure") == "-") std::printf("%s", csv.c_str());
        else if (auto st = fs::write_safely(fs::Path(p.get("measure")), csv); !st) return error(st.error().message);
        if (!p.has("out")) return 0;
    }
    math::Vec3 color{0.80f, 0.66f, 0.56f};
    if (std::sscanf(p.get("color").c_str(), "%f,%f,%f", &color.x, &color.y, &color.z) != 3)
        return error("--color needs r,g,b");
    std::span<const std::uint8_t> clips;
    if (!p.has("no-clips"))
        clips = project::starter_character_glb(
            *project::find_starter_character("mannequin_m"));
    std::string shown_pose = p.has("pose") ? p.get("pose") : std::string{};
    // The design file's own pose (ADR-2415) as a single-key clip, and with --pose custom the shown pose.
    std::optional<anatomy::Pose> custom_pose;
    if (file_look && !file_look->pose.empty()) {
        float miss_m = 0;
        custom_pose = anatomy::pose(body, file_look->pose, &miss_m);
        if (!custom_pose) return error(std::format("{}: unknown pose preset '{}'", p.get("params"), file_look->pose.base));
        if (miss_m > 0.01f)
            std::fprintf(stderr, "warning: %s: a pose.reach target is %.0f mm out of reach\n", p.get("params").c_str(), double(miss_m) * 1000.0);
    }
    if (shown_pose == "custom") {
        if (!custom_pose) return error("--pose custom needs a design file with pose lines");
        shown_pose.clear();
    }
    // Captured motion (ADR-0623): BVH body motion and / or ARKit face curves as one extra clip.
    std::vector<anatomy::MotionClip> motion;
    if (p.has("mocap") || p.has("face")) {
        anatomy::capture::Clip clip;
        if (p.has("mocap")) {
            const std::string mocap_path = p.get("mocap");
            std::string ext = fs::Path(mocap_path).extension().string();
            for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
            anatomy::capture::BvhResult parsed;
            if (ext == ".fbx") { // ADR-1140
                auto bytes = fs::read_binary(fs::Path(mocap_path));
                if (!bytes) return error(bytes.error().message);
                anatomy::capture::FbxOptions fo;
                fo.take = p.get("mocap-take");
                fo.fps = std::strtof(p.get("mocap-fps").c_str(), nullptr);
                parsed = anatomy::capture::parse_fbx(bytes.value(), fo);
            } else {
                auto t = fs::read_text(fs::Path(mocap_path));
                if (!t) return error(t.error().message);
                parsed = anatomy::capture::parse_bvh(t.value());
            }
            if (!parsed.bvh) return error(std::format("{}: {}", p.get("mocap"), parsed.error));
            anatomy::capture::RetargetOptions ro;
            ro.fps = std::strtof(p.get("mocap-fps").c_str(), nullptr);
            ro.yaw_degrees = std::strtof(p.get("mocap-yaw").c_str(), nullptr);
            ro.unit_scale = std::strtof(p.get("mocap-scale").c_str(), nullptr);
            ro.in_place = p.has("in-place");
            ro.ground = !p.has("no-ground");
            anatomy::capture::RetargetReport rep;
            clip = anatomy::capture::retarget(body, *parsed.bvh, ro, &rep);
            if (!rep.warning.empty()) std::fprintf(stderr, "warning: %s\n", rep.warning.c_str());
            std::fprintf(stderr, "mocap: %zu body joints driven, %zu kept at rest, %zu source joints unused, %zu frames\n",
                         rep.mapped.size(), rep.unmapped.size(), rep.unused.size(), clip.frames());
            if (p.has("mocap-feet")) { // ADR-1142
                const anatomy::capture::ContactReport cr = anatomy::capture::fix_foot_contacts(body, clip);
                std::fprintf(stderr, "feet: %zu contacts pinned, slide %.1f -> %.1f mm, hips lowered up to %.1f mm\n",
                             cr.contacts, double(cr.slide_before) * 1000.0, double(cr.slide_after) * 1000.0,
                             double(cr.hips_drop) * 1000.0);
                if (cr.toe_contacts > 0) // ADR-1164
                    std::fprintf(stderr, "toes: %zu contacts pinned, slide %.1f -> %.1f mm\n", cr.toe_contacts,
                                 double(cr.toe_slide_before) * 1000.0, double(cr.toe_slide_after) * 1000.0);
            }
            if (p.has("mocap-root")) { // ADR-1161, after the feet so the pins see the final pose
                const anatomy::capture::RootMotionReport rr = anatomy::capture::extract_root_motion(body, clip);
                if (!rr.warning.empty()) std::fprintf(stderr, "warning: root motion: %s\n", rr.warning.c_str());
                if (rr.extracted)
                    std::fprintf(stderr, "root: trajectory %.2f m (%.2f m start to end), turn %.0f deg, hips sway up to %.1f mm\n",
                                 double(rr.distance), double(rr.travel), double(rr.turn) * 57.29578,
                                 double(rr.sway) * 1000.0);
            }
        }
        if (p.has("face")) {
            if (p.has("no-face")) return error("--face needs the expression blend shapes (drop --no-face)");
            auto t = fs::read_text(fs::Path(p.get("face")));
            if (!t) return error(t.error().message);
            const auto parsed = anatomy::capture::parse_face(t.value());
            if (!parsed.track) return error(std::format("{}: {}", p.get("face"), parsed.error));
            std::fprintf(stderr, "face: %s, %zu frames, %u of 52 channels\n", parsed.track->format.c_str(), parsed.track->times.size(),
                         parsed.track->matched);
            anatomy::capture::add_face(clip, *parsed.track, std::strtof(p.get("face-offset").c_str(), nullptr));
        }
        clip.name = p.get("clip-name");
        if (clip.frames() == 0) return error("the capture has no frames");
        motion.push_back(std::move(clip));
    }
    if (custom_pose && !p.has("no-poses")) {
        anatomy::MotionClip pc;
        pc.name = p.get("pose-clip");
        if (pc.name.empty()) return error("--pose-clip needs a name");
        // Two constant keys one second apart, like the Pose_* preset clips (ADR-0603).
        pc.times = {0.0f, 1.0f};
        pc.rotations = custom_pose->rotation;
        pc.rotations.insert(pc.rotations.end(), custom_pose->rotation.begin(), custom_pose->rotation.end());
        for (std::size_t j = 0; j < body.joints.size(); ++j)
            if (body.joints[j].parent < 0) {
                pc.root_translation = {custom_pose->translation[j], custom_pose->translation[j]};
                break;
            }
        std::printf("%s: the design's pose as clip '%s'%s\n", p.get("params").c_str(), pc.name.c_str(),
                    p.get("pose") == "custom" ? ", also the shown pose" : "");
        motion.push_back(std::move(pc));
    }
    if (!jiggle.joints.empty()) {
        // The starter clips come across as sampled clips so their jiggle joints can be baked.
        std::vector<anatomy::MotionClip> baked = clips.empty() ? std::vector<anatomy::MotionClip>{} : anatomy::read_clips(body, clips);
        for (anatomy::MotionClip& m : motion) baked.push_back(std::move(m));
        for (anatomy::MotionClip& m : baked) {
            const anatomy::tissue::JiggleBake bk = anatomy::tissue::bake_jiggle(body, soft_tissue, jiggle, m);
            std::fprintf(stderr, "soft tissue: %s, %u frames, up to %.0f mm, fit %.1f mm RMS\n", m.name.c_str(), bk.frames,
                         double(bk.travel_mm), double(bk.fit_rms_mm));
        }
        motion = std::move(baked);
        clips = {};
    }
    const std::vector<std::uint8_t> glb = anatomy::write_glb(body, p.get("name"), clips, color, !p.has("no-poses"), shown_pose,
                                                                 !p.has("no-face"), face_weights, motion, p.has("runtime-correctives"),
                                                                 p.has("pose") && p.get("pose") == "custom" ? &*custom_pose : nullptr);
    const std::string_view bytes(reinterpret_cast<const char*>(glb.data()), glb.size());
    if (auto st = fs::write_safely(fs::Path(p.get("out")), bytes); !st) return error(st.error().message);
    // Round-trip through the importer and the starter-character checks.
    assets::ModelImportSettings settings;
    settings.max_texture_size = 4;
    auto model = assets::import_gltf_memory(glb, p.get("out"), settings);
    if (!model) return error(model.error().message);
    project::CharacterValidationOptions vo;
    vo.require_controller_clips = !clips.empty();
    const auto r = project::validate_character(*model, vo);
    for (const auto& i : r.issues) std::fprintf(stderr, "[%s] %s\n", i.code.c_str(), i.message.c_str());
    std::printf("%s: %u joints, %zu triangles, %zu clips, %.3f m tall, generated in %.2f ms\n", p.get("out").c_str(), r.joints,
                r.triangles, r.clips, double(body.height_m), body.stats.milliseconds);
    return r.ok() ? 0 : 1;
}

int cmd_human(const std::vector<std::string>& a) {
    cli::Parser p("gamut human", "Generate a rigged human character from MakeHuman sliders");
    p.positional("mhm", "a MakeHuman / MPFB2 .mhm save (default: the average human)", false)
        .option("out", "output .gltf file")
        .option("name", "character name", "Human")
        .option("height", "metres from soles to the top of the head (0 = the sliders' size)", "0")
        .option("gender", "0 female .. 1 male, overrides the .mhm value")
        .option("data", "MakeHuman asset folder (base.obj, targets/, default.mhskel ...); default: GAMUT_MAKEHUMAN_DIR, "
                        "data/makehuman beside bin/, else the source tree")
        .flag("no-eyes", "skip the eye proxy")
        .flag("no-clips", "do not copy the starter characters' clip library");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    if (!p.has("out")) return error("--out is required\n" + p.help());
    human::HumanSpec spec;
    if (p.has("mhm")) {
        auto text = fs::read_text(fs::Path(p.get("mhm")));
        if (!text) return error(text.error().message);
        auto parsed = human::parse_mhm(text.value());
        if (!parsed) return error(parsed.error().message);
        spec = std::move(parsed).value();
    }
    for (const char* n : {"gender", "height"})
        if (p.has(n) && !float_option(p, n)) return error(std::format("--{} must be a number", n));
    if (p.has("gender")) spec.phenotype.gender = std::clamp(*float_option(p, "gender"), 0.0f, 1.0f);
    assets::HumanModelOptions o;
    o.name = p.get("name");
    o.height = float_option(p, "height").value_or(0.0f);
    o.eyes = !p.has("no-eyes");
    std::optional<assets::CookedModel> clips;
    if (!p.has("no-clips")) {
        const auto* mannequin_m = project::find_starter_character("mannequin_m");
        assets::ModelImportSettings settings;
        settings.max_texture_size = 4;
        auto m = assets::import_gltf_memory(project::starter_character_glb(*mannequin_m), mannequin_m->model_path, settings);
        if (!m) return error(m.error().message);
        clips = std::move(m).value();
        o.clips_from = &*clips;
    }
    const fs::Path data = p.has("data") ? fs::Path(p.get("data")) : assets::default_makehuman_dir();
    if (data.empty()) return error("the MakeHuman data is not installed; pass --data <folder>");
    auto model = assets::build_human_model(spec, data, o);
    if (!model) return error(model.error().message);
    project::CharacterValidationOptions vo;
    vo.require_controller_clips = clips.has_value();
    const auto r = project::validate_character(*model, vo);
    if (!r.ok())
        for (const auto& i : r.issues) std::fprintf(stderr, "[%s] %s\n", i.code.c_str(), i.message.c_str());
    if (auto st = assets::export_gltf(*model, fs::Path(p.get("out"))); !st) return error(st.error().message);
    std::printf("%s: %u joints, %zu sockets, %zu triangles, %zu clips, %.3f m tall\n", p.get("out").c_str(), r.joints,
                r.sockets, r.triangles, r.clips, static_cast<double>(r.height));
    return r.ok() ? 0 : 1;
}

// Character validation (docs/CHARACTERS.md#validating-a-character): imports a .glb/.gltf/.fbx (or
// an embedded starter character by id) and reports what would break the templates, the shared
// controller or socket attachment. Exit 1 when there are errors.
// A prefab of an imported model (ADR-1347): what dropping the model into Studio's scene and
// choosing Create Prefab makes, for scripted and CI pipelines (e.g. `gamut body` -> prefab).
int cmd_prefab(const std::vector<std::string>& a) {
    cli::Parser p("gamut prefab", "Make a prefab from a model asset of a project");
    p.positional("project", "project folder", true)
        .positional("model", "the model's path in the project (e.g. assets/models/hero.glb)", true)
        .option("out", "prefab path in the project (e.g. assets/prefabs/hero.vprefab)")
        .option("name", "root entity name (default: the model's file name)")
        .option("clip", "clip the root's Animator plays (default: the model's first)")
        .flag("character", "set up like a starter character: Idle clip, natural eyes and facial expressions");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    if (!p.has("out")) return error("--out is required\n" + p.help());
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    auto db = assets::AssetDatabase::open(proj->root());
    if (!db) return error(db.error().message);
    std::string rel = p.get("model");
    for (char& c : rel) if (c == '\\') c = '/';
    if (rel.starts_with("./")) rel.erase(0, 2);
    if (rel.starts_with("assets/")) rel.erase(0, 7); // asset paths are relative to assets/
    const assets::AssetRecord* rec = (*db)->find_path(rel);
    if (!rec) return error(std::format("'{}' is not an asset of the project", p.get("model")));
    if (rec->kind != assets::AssetKind::Model) return error(std::format("'{}' is not a model", rec->path));
    const Uuid uuid = rec->uuid;
    const std::string model_path = rec->path;
    jobs::JobSystem jobs;
    (void)(*db)->import_all(&jobs);
    auto model = (*db)->load_model(uuid);
    if (!model) return error(std::format("cannot load '{}': {}", model_path, model.error().message));
    project::register_components();
    scene::Scene s;
    const std::string name = p.has("name") ? p.get("name") : fs::Path(model_path).stem().string();
    const scene::Entity root = assets::instantiate_model(s, uuid, *model, name);
    auto* animator = s.world().get<animation::AnimatorComponent>(root);
    const std::string clip = p.has("clip") ? p.get("clip") : p.has("character") ? std::string("Idle") : std::string();
    if (!clip.empty()) {
        if (!animator) return error(std::format("'{}' has no animations, so --clip has nothing to play", model_path));
        const bool known = std::ranges::any_of(model->animations, [&](const auto& c) { return c.name == clip; });
        if (!known) return error(std::format("'{}' has no clip '{}'", model_path, clip));
        animator->clip = clip;
    }
    if (p.has("character") && animator) {
        if (!s.world().has<animation::EyesComponent>(root)) s.world().add<animation::EyesComponent>(root);
        if (!s.world().has<animation::ExpressionComponent>(root)) s.world().add<animation::ExpressionComponent>(root);
    }
    s.update_transforms();
    scene::Prefab prefab = scene::make_prefab(s, root);
    prefab.name = name;
    const fs::Path out = proj->root() / fs::Path(p.get("out"));
    if (auto st = scene::save_prefab_file(prefab, out); !st) return error(st.error().message);
    std::printf("%s: %zu entities from %s\n", p.get("out").c_str(), prefab.size(), model_path.c_str());
    return 0;
}

// gamut terrain (ADR-1353): a .vterrain from fractal noise, a heightmap file or a flat field,
// shaped by an optional list of brush operations (the Studio terrain tools' maths) and painted by
// height and slope.
// `gamut groom-import` (ADR-1935): an Alembic groom (Maya XGen, Houdini, Ornatrix, Yeti, the
// Unreal groom attributes) as a .vgroom a Groom component draws.
int cmd_groom_import(const std::vector<std::string>& a) {
    cli::Parser p("gamut groom-import", "Convert an Alembic (Ogawa) groom into a .vgroom");
    p.positional("file", "Alembic file (.abc)", true)
        .option("out", "the .vgroom to write")
        .option("scale", "file units to metres (DCC grooms are centimetres)", "0.01")
        .option("segments", "guide segments; 0 = from the curves", "0")
        .option("strands-per-guide", "without groom_guide curves, one strand in this many becomes a guide", "64")
        .option("name", "groom name (default: the file name)")
        .flag("json", "print a JSON summary");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    if (!p.has("out")) return error("--out is required\n" + p.help());
    const fs::Path in(p.get("file")), out(p.get("out"));
    if (out.extension() != ".vgroom") return error("--out must end in .vgroom");
    groom::AlembicImport opt;
    char* end = nullptr;
    const std::string sc = p.get("scale");
    opt.scale = std::strtof(sc.c_str(), &end);
    if (sc.empty() || end != sc.c_str() + sc.size() || !(opt.scale > 0) || !std::isfinite(opt.scale)) return error("--scale must be a positive number");
    const auto count = [&](const char* name, std::uint32_t lo, std::uint32_t hi, std::uint32_t& v) {
        const std::string t = p.get(name);
        char* e = nullptr;
        const unsigned long n = std::strtoul(t.c_str(), &e, 10);
        if (t.empty() || e != t.c_str() + t.size() || n < lo || n > hi) return false;
        v = static_cast<std::uint32_t>(n);
        return true;
    };
    if (!count("segments", 0, groom::kMaxGuideSegments, opt.segments)) return error("--segments must be 0..128");
    if (!count("strands-per-guide", 1, 100000, opt.strands_per_guide)) return error("--strands-per-guide must be 1..100000");
    auto bytes = fs::read_binary(in);
    if (!bytes) return error(std::format("{}: {}", in.string(), bytes.error().message));
    groom::AlembicReport rep;
    auto g = groom::import_alembic_groom(*bytes, opt, &rep, p.has("name") ? p.get("name") : in.stem().string());
    if (!g) return error(std::format("{}: {}", in.string(), g.error().message));
    if (out.has_parent_path()) std::filesystem::create_directories(out.parent_path());
    if (auto st = fs::write_text_atomic(out, json::stringify(groom::to_json(*g))); !st) return error(st.error().message);
    std::size_t guides = 0, strands = 0;
    for (const groom::Layer& l : g->layers) guides += l.guides.size(), strands += l.authored_strands;
    if (p.has("json")) {
        json::Value o = json::Value::object();
        o.set("out", out.string());
        o.set("layers", static_cast<std::int64_t>(g->layers.size()));
        o.set("guides", static_cast<std::int64_t>(guides));
        o.set("strands", static_cast<std::int64_t>(strands));
        o.set("curves", static_cast<std::int64_t>(rep.curves));
        o.set("file_guides", static_cast<std::int64_t>(rep.file_guides));
        o.set("skipped", static_cast<std::int64_t>(rep.skipped));
        o.set("frames", static_cast<std::int64_t>(rep.frames)); // ADR-2312
        o.set("fps", rep.fps);
        std::printf("%s\n", json::stringify(o).c_str());
    } else {
        std::printf("%s: %zu layers, %zu guides, %zu strands from %u curves (%u marked as guides, %u skipped)\n", out.string().c_str(),
                    g->layers.size(), guides, strands, rep.curves, rep.file_guides, rep.skipped);
        if (rep.frames > 1) std::printf("guide cache: %u frames at %g fps\n", rep.frames, static_cast<double>(rep.fps)); // ADR-2312
    }
    return 0;
}

// `gamut groom-fit` (ADR-2309): a .vgroom authored on one head carried onto another head with
// groom::fit_groom (ADR-2305). Heads of the same topology pair vertex with vertex; others need
// landmark pairs in a JSON file {"source": [[x,y,z]...], "target": [[x,y,z]...]}.
int cmd_groom_fit(const std::vector<std::string>& a) {
    cli::Parser p("gamut groom-fit", "Fit a .vgroom authored on one head mesh onto another");
    p.positional("groom", "the .vgroom to fit", true)
        .option("source", "OBJ of the head the groom was authored on")
        .option("target", "OBJ of the head to fit it to")
        .option("out", "the .vgroom to write")
        .option("landmarks", "JSON landmark pairs, for heads of different topology")
        .option("scale", "OBJ units to metres (both meshes)", "1")
        .option("samples", "RBF centres, at most (4..2048)", "256")
        .option("smoothing", "regularisation; 0 interpolates the centres exactly", "0")
        .flag("json", "print a JSON summary");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    for (const char* need : {"source", "target", "out"})
        if (!p.has(need)) return error(std::format("--{} is required\n{}", need, p.help()));
    const fs::Path out(p.get("out"));
    if (out.extension() != ".vgroom") return error("--out must end in .vgroom");
    const auto number = [&](const char* name, float& v) {
        const std::string t = p.get(name);
        char* e = nullptr;
        const float f = std::strtof(t.c_str(), &e);
        if (t.empty() || e != t.c_str() + t.size() || !std::isfinite(f)) return false;
        v = f;
        return true;
    };
    float scale = 1, samples = 256, smoothing = 0;
    if (!number("scale", scale) || !(scale > 0)) return error("--scale must be a positive number");
    if (!number("samples", samples) || samples < 4 || samples > 2048) return error("--samples must be 4..2048");
    if (!number("smoothing", smoothing) || smoothing < 0) return error("--smoothing must be 0 or more");
    const auto load_head = [&](const char* opt, groom::Surface& out_s) -> std::string {
        const std::string file = p.get(opt);
        auto text = fs::read_text(fs::Path(file));
        if (!text) return std::format("--{} {}: {}", opt, file, text.error().message);
        anatomy::mimic::ConformMesh mesh;
        std::string why;
        if (!anatomy::mimic::read_obj(*text, mesh, why)) return std::format("--{} {}: {}", opt, file, why);
        if (mesh.indices.empty()) return std::format("--{} {}: no triangles", opt, file);
        out_s.positions.reserve(mesh.positions.size());
        for (const math::Vec3& v : mesh.positions) out_s.positions.push_back(v * scale);
        out_s.indices = std::move(mesh.indices);
        return {};
    };
    groom::Surface source, target;
    if (auto why = load_head("source", source); !why.empty()) return error(why);
    if (auto why = load_head("target", target); !why.empty()) return error(why);
    std::vector<math::Vec3> from_marks, to_marks;
    if (p.has("landmarks")) {
        auto text = fs::read_text(fs::Path(p.get("landmarks")));
        if (!text) return error(std::format("--landmarks: {}", text.error().message));
        auto marks = groom::parse_landmarks(*text, scale);
        if (!marks) return error(std::format("--landmarks: {}", marks.error().message));
        from_marks = std::move(marks->source);
        to_marks = std::move(marks->target);
    }
    const fs::Path in(p.get("groom"));
    auto text = fs::read_text(in);
    if (!text) return error(std::format("{}: {}", in.string(), text.error().message));
    auto g = groom::parse_groom(*text);
    if (!g) return error(std::format("{}: {}", in.string(), g.error().message));
    groom::FitOptions opt;
    opt.samples = static_cast<std::uint32_t>(samples);
    opt.smoothing = smoothing;
    opt.source_landmarks = from_marks;
    opt.target_landmarks = to_marks;
    groom::FitReport rep;
    auto fitted = groom::fit_groom(*g, source, target, opt, &rep);
    if (!fitted) return error(std::format("{}: {}", in.string(), fitted.error().message));
    if (out.has_parent_path()) std::filesystem::create_directories(out.parent_path());
    if (auto st = fs::write_text_atomic(out, json::stringify(groom::to_json(*fitted))); !st) return error(st.error().message);
    if (p.has("json")) {
        json::Value o = json::Value::object();
        o.set("out", out.string());
        o.set("same_topology", rep.same_topology);
        o.set("centres", static_cast<std::int64_t>(rep.centres));
        o.set("max_centre_error", static_cast<double>(rep.max_centre_error));
        o.set("max_root_offset", static_cast<double>(rep.max_root_offset));
        o.set("guides", static_cast<std::int64_t>(rep.guides));
        o.set("strands", static_cast<std::int64_t>(rep.authored_strands));
        std::printf("%s\n", json::stringify(o).c_str());
    } else {
        std::printf("%s: %u guides and %u strands fitted (%s, %u centres, max centre error %.2f mm, max root offset %.2f mm)\n",
                    out.string().c_str(), rep.guides, rep.authored_strands, rep.same_topology ? "same topology" : "landmarks",
                    rep.centres, rep.max_centre_error * 1000.0, rep.max_root_offset * 1000.0);
    }
    return 0;
}

int cmd_terrain(const std::vector<std::string>& a) {
    cli::Parser p("gamut terrain", "Make a terrain (.vterrain) for a project");
    p.positional("project", "project folder", true)
        .option("out", "terrain path in the project (e.g. assets/terrain/valley.vterrain)")
        .option("resolution", "samples per side, 2^n + 1 (33 .. 4097)", "257")
        .option("size", "terrain size x,y,z in metres (y = the height of a normalized 1.0); used for slopes and brush radii", "256,40,256")
        .option("heightmap", "import heights from a PNG, raw, EXR, TIFF or PFM file instead of generating them")
        .option("flat", "start flat at this normalized height instead of generating hills")
        .option("seed", "noise seed", "1")
        .option("octaves", "noise octaves", "5")
        .option("frequency", "features across the terrain at the first octave", "3")
        .option("persistence", "amplitude ratio between octaves", "0.5")
        .option("base", "normalized height added everywhere", "0.15")
        .option("amplitude", "normalized height range of the noise", "0.6")
        .option("ridge", "0 = rolling hills .. 1 = sharp ridges", "0")
        .option("ops", "JSON file with a list of brush operations applied in order (see the Terrain section of docs/USER_GUIDE.md)")
        .option("slope-start", "auto paint: degrees where layer 1 (rock) fades in", "25")
        .option("slope-end", "auto paint: degrees where layer 1 is full", "40")
        .option("low", "auto paint: normalized height below which layer 2 (sand) is painted", "0.12")
        .option("high", "auto paint: normalized height above which layer 3 (snow) is painted", "0.7")
        .flag("no-paint", "keep layer 0 everywhere instead of painting by height and slope")
        .flag("json", "print a JSON summary");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    if (!p.has("out")) return error("--out is required\n" + p.help());
    if (fs::Path(p.get("out")).extension() != terrain::kTerrainExtension) return error("--out must end in .vterrain");
    const auto number = [&](const char* name, float& out) -> bool {
        const std::string v = p.get(name);
        char* end = nullptr;
        const float f = std::strtof(v.c_str(), &end);
        if (v.empty() || end != v.c_str() + v.size() || !std::isfinite(f)) return false;
        out = f;
        return true;
    };
    float res_f = 0;
    if (!number("resolution", res_f) || res_f < 0 || res_f > 1e6f || !terrain::valid_resolution(static_cast<std::uint32_t>(res_f)))
        return error("--resolution must be 2^n + 1 between 33 and 4097");
    const auto resolution = static_cast<std::uint32_t>(res_f);
    math::Vec3 size;
    if (std::sscanf(p.get("size").c_str(), "%f,%f,%f", &size.x, &size.y, &size.z) != 3 || !(size.x > 0) || !(size.y > 0) ||
        !(size.z > 0) || !std::isfinite(size.x + size.y + size.z))
        return error("--size needs x,y,z above 0");
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    const auto same = [](std::string_view x, std::string_view y) {
        return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin(), [](char c, char d) {
                   return std::tolower(static_cast<unsigned char>(c)) == std::tolower(static_cast<unsigned char>(d));
               });
    };

    terrain::Heightfield hf;
    std::string source = "noise";
    if (p.has("heightmap")) {
        terrain::HeightmapImport imp;
        imp.resolution = resolution;
        auto loaded = terrain::import_heightmap_file(fs::Path(p.get("heightmap")), imp);
        if (!loaded) return error(std::format("--heightmap: {}", loaded.error().message));
        hf = std::move(*loaded);
        source = "heightmap";
    } else {
        float flat = 0;
        if (p.has("flat") && (!number("flat", flat) || flat < 0 || flat > 1)) return error("--flat must be 0..1");
        auto made = terrain::make_flat(resolution, flat);
        if (!made) return error(made.error().message);
        hf = std::move(*made);
        if (p.has("flat")) {
            source = "flat";
        } else {
            terrain::GenerateSettings g;
            float seed = 1, octaves = 5;
            if (!number("seed", seed) || seed < 0 || seed > 4e9f || !number("octaves", octaves) || octaves < 1 || octaves > 12 ||
                !number("frequency", g.frequency) || !(g.frequency > 0) || !number("persistence", g.persistence) ||
                !number("base", g.base) || !number("amplitude", g.amplitude) || !number("ridge", g.ridge))
                return error("bad noise setting (--seed >= 0, --octaves 1..12, --frequency > 0, numbers elsewhere)");
            g.seed = static_cast<std::uint64_t>(seed);
            g.octaves = static_cast<std::uint32_t>(octaves);
            terrain::generate(hf, g);
        }
    }

    terrain::AutoPaintSettings paint;
    if (!number("slope-start", paint.slope_start) || !number("slope-end", paint.slope_end) || !number("low", paint.low) ||
        !number("high", paint.high))
        return error("bad auto paint setting");
    bool painted = false;
    std::size_t ops_applied = 0;
    if (p.has("ops")) {
        auto text = fs::read_text(fs::Path(p.get("ops")), 1u << 24);
        if (!text) return error(std::format("--ops: {}", text.error().message));
        auto doc = json::parse(*text);
        if (!doc) return error(std::format("--ops: {}", doc.error().message));
        const json::Value* list = doc->is_array() ? &*doc : doc->find("ops");
        if (!list || !list->is_array()) return error("--ops must be a JSON array of operations (or an object with \"ops\")");
        for (std::size_t i = 0; i < list->size(); ++i) {
            const json::Value& op = (*list)[i];
            const std::string where = std::format("--ops[{}]", i);
            if (!op.is_object()) return error(where + ": not an object");
            const std::string mode = op["mode"].as_string_or("");
            const auto num = [&](std::string_view key, float fallback) {
                const float v = op[key].as_float(fallback);
                return std::isfinite(v) ? v : fallback;
            };
            if (mode == "auto_paint") {
                terrain::AutoPaintSettings s = paint;
                s.slope_start = num("slope_start", s.slope_start);
                s.slope_end = num("slope_end", s.slope_end);
                s.low = num("low", s.low);
                s.high = num("high", s.high);
                s.blend = num("blend", s.blend);
                terrain::auto_paint(hf, size, s);
                painted = true;
                ++ops_applied;
                continue;
            }
            terrain::Brush b;
            bool known = false;
            for (std::uint32_t m = 0; m <= static_cast<std::uint32_t>(terrain::BrushMode::Stamp); ++m)
                if (same(terrain::brush_mode_name(static_cast<terrain::BrushMode>(m)), mode)) {
                    b.mode = static_cast<terrain::BrushMode>(m);
                    known = true;
                }
            if (!known) {
                std::string modes = "auto_paint";
                const auto lower = [](std::string_view n) { std::string s(n); for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; };
                for (std::uint32_t m = 0; m <= static_cast<std::uint32_t>(terrain::BrushMode::Stamp); ++m)
                    modes += ", " + lower(terrain::brush_mode_name(static_cast<terrain::BrushMode>(m)));
                return error(std::format("{}: unknown mode '{}' (one of {})", where, mode, modes));
            }
            b.radius = std::clamp(num("radius", b.radius), 0.01f, 1e5f);
            b.strength = std::clamp(num("strength", 1.0f), 0.0f, 1.0f);
            b.falloff = std::clamp(num("falloff", b.falloff), 0.0f, 1.0f);
            b.target = std::clamp(num("height", b.target), 0.0f, 1.0f);
            b.scale = std::clamp(num("scale", b.scale), 0.01f, 1e5f);
            b.step = std::clamp(num("step", b.step), 0.01f, 1e5f);
            b.seed = static_cast<std::uint32_t>(std::clamp<std::int64_t>(op["seed"].as_int(1), 0, UINT32_MAX));
            b.layer = static_cast<std::uint32_t>(std::clamp<std::int64_t>(op["layer"].as_int(0), 0, terrain::kMaxLayers - 1));
            b.channel = static_cast<std::uint32_t>(std::clamp<std::int64_t>(op["channel"].as_int(0), 0, terrain::kFoliageChannels));
            b.rotation = num("rotation", 0.0f);
            if (b.mode == terrain::BrushMode::Stamp) {
                const std::string shape = op["shape"].as_string_or("hill");
                std::optional<terrain::StampPreset> preset;
                for (std::uint32_t s = 0; s < terrain::kStampPresetCount; ++s)
                    if (same(terrain::stamp_preset_name(static_cast<terrain::StampPreset>(s)), shape)) preset = static_cast<terrain::StampPreset>(s);
                if (!preset) return error(std::format("{}: unknown stamp shape '{}'", where, shape));
                b.stamp = std::make_shared<const terrain::StampShape>(terrain::make_stamp(*preset, b.seed));
                b.stamp_height = std::clamp(num("stamp_height", b.stamp_height), -1e4f, 1e4f);
            }
            const float x = num("x", 0.0f), z = num("z", 0.0f);
            const float amount = std::clamp(num("amount", 1.0f), 0.0f, 1e4f);
            (void)terrain::apply_brush(hf, size, b, x, z, amount);
            if (b.mode == terrain::BrushMode::Paint) painted = true;
            ++ops_applied;
        }
    }
    if (!painted && !p.has("no-paint")) terrain::auto_paint(hf, size, paint);

    const fs::Path out = proj->root() / fs::Path(p.get("out"));
    std::error_code ec;
    std::filesystem::create_directories(out.parent_path(), ec);
    if (auto st = terrain::save_file(out, hf); !st) return error(st.error().message);

    float lo = 1, hi = 0;
    for (const float h : hf.heights) lo = std::min(lo, h), hi = std::max(hi, h);
    std::array<double, terrain::kMaxLayers> cover{};
    for (std::size_t i = 0; i < hf.splat_count(); ++i) {
        const auto w = hf.sample_weights(i);
        for (std::size_t l = 0; l < w.size(); ++l) cover[l] += w[l];
    }
    for (double& c : cover) c = 100.0 * c / static_cast<double>(std::max<std::size_t>(1, hf.splat_count()));
    if (p.has("json")) {
        json::Value doc = json::Value::object();
        doc.set("out", p.get("out"));
        doc.set("resolution", static_cast<double>(hf.resolution));
        doc.set("source", source);
        doc.set("ops", static_cast<double>(ops_applied));
        doc.set("min_height", static_cast<double>(lo * size.y));
        doc.set("max_height", static_cast<double>(hi * size.y));
        json::Value layers = json::Value::array();
        for (std::size_t l = 0; l < terrain::kMaxLayers; ++l)
            if (cover[l] > 0.0) {
                json::Value e = json::Value::object();
                e.set("layer", static_cast<double>(l));
                e.set("percent", cover[l]);
                layers.push(std::move(e));
            }
        doc.set("layers", std::move(layers));
        std::printf("%s\n", json::stringify(doc, true).c_str());
    } else {
        std::string layers;
        for (std::size_t l = 0; l < terrain::kMaxLayers; ++l)
            if (cover[l] >= 0.05) layers += std::format("{}layer {} {:.1f}%", layers.empty() ? "" : ", ", l, cover[l]);
        std::printf("%s: %u x %u samples from %s, %zu operations, heights %.2f .. %.2f m; %s\n", p.get("out").c_str(), hf.resolution,
                    hf.resolution, source.c_str(), ops_applied, static_cast<double>(lo * size.y), static_cast<double>(hi * size.y),
                    layers.c_str());
    }
    return 0;
}

int cmd_character_check(const std::vector<std::string>& a) {
    cli::Parser p("gamut character-check", "Check that a model can replace a Gamut starter character");
    p.positional("model", "a .glb, .gltf or .fbx file, or the starter character id (mannequin_m)", true)
        .flag("json", "print the report as JSON")
        .flag("any-joints", "do not warn when the joint count differs from the Gamut skeleton")
        .flag("strict", "treat warnings as errors (exit 1)");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    const std::string what = p.get("model");
    assets::ModelImportSettings settings;
    settings.max_texture_size = 256; // the check needs which maps exist, not their full resolution
    settings.optimize_meshes = true;
    assets::ImportResult import_info;
    Result<assets::CookedModel> model = make_error(ErrorCode::NotFound, "");
    if (const auto* starter = project::find_starter_character(what)) {
        model = assets::import_gltf_memory(project::starter_character_glb(*starter), std::string(starter->model_path),
                                           settings, &import_info);
    } else {
        const fs::Path path(what);
        std::string ext = path.extension().string();
        std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (!std::filesystem::exists(path)) return error(std::format("'{}' is neither a file nor a starter character id", what));
        const fs::Path sandbox = std::filesystem::absolute(path).parent_path();
        if (ext == ".fbx" || ext == ".obj") model = assets::import_fbx(path, settings, sandbox, &import_info);
        else if (ext == ".blend") model = assets::import_blend(path, settings, &import_info); // ADR-1157
        else model = assets::import_gltf(path, settings, sandbox, &import_info);
    }
    if (!model) return error(model.error().message);
    project::CharacterValidationOptions o;
    if (p.has("any-joints")) o.expect_joint_count = 0;
    const auto r = project::validate_character(*model, o);
    const bool failed = !r.ok() || (p.has("strict") && !r.issues.empty());
    using Sev = project::CharacterIssue::Severity;
    if (p.has("json")) {
        json::Value doc = json::Value::object();
        doc.set("model", what);
        doc.set("ok", !failed);
        doc.set("joints", static_cast<double>(r.joints));
        doc.set("sockets", static_cast<double>(r.sockets));
        doc.set("triangles", static_cast<double>(r.triangles));
        doc.set("lods", static_cast<double>(r.lods));
        doc.set("clips", static_cast<double>(r.clips));
        doc.set("morph_targets", static_cast<double>(r.morphs));
        doc.set("materials", static_cast<double>(r.materials));
        doc.set("textures", static_cast<double>(r.textures));
        doc.set("height", static_cast<double>(r.height));
        json::Value issues = json::Value::array();
        for (const auto& i : r.issues) {
            json::Value v = json::Value::object();
            v.set("severity", i.severity == Sev::Error ? "error" : "warning");
            v.set("code", i.code);
            v.set("message", i.message);
            issues.push(std::move(v));
        }
        for (const auto& w : import_info.warnings) {
            json::Value v = json::Value::object();
            v.set("severity", "warning");
            v.set("code", "import");
            v.set("message", w);
            issues.push(std::move(v));
        }
        doc.set("issues", std::move(issues));
        std::printf("%s\n", json::stringify(doc, true).c_str());
        return failed ? 1 : 0;
    }
    std::printf("%s: %u joints, %zu/%zu sockets, %zu triangles, %u LODs, %zu clips, %zu morph targets, %zu materials, "
                "%zu textures, %.3f m tall\n",
                what.c_str(), r.joints, r.sockets, project::character_socket_names().size(), r.triangles, r.lods, r.clips,
                r.morphs, r.materials, r.textures, static_cast<double>(r.height));
    for (const auto& w : import_info.warnings) std::printf("  warning [import] %s\n", w.c_str());
    for (const auto& i : r.issues)
        std::printf("  %s [%s] %s\n", i.severity == Sev::Error ? "error" : "warning", i.code.c_str(), i.message.c_str());
    std::printf("%s: %zu errors, %zu warnings\n", failed ? "FAILED" : "OK", r.count(Sev::Error),
                r.count(Sev::Warning) + import_info.warnings.size());
    return failed ? 1 : 0;
}

int cmd_templates() {
    for (const auto& t : project::templates()) std::printf("%-12s %-12s %s\n", t.id.c_str(), t.display_name.c_str(), t.description.c_str());
    return 0;
}

int cmd_info(const std::vector<std::string>& a) {
    cli::Parser p("gamut info", "Show a project");
    p.positional("project", "project folder", true);
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    const auto& s = proj->settings();
    std::printf("name:          %s\nroot:          %s\ntemplate:      %s\nengine:        %s\nstartup scene: %s\nwindow:        %dx%d vsync=%s\n",
                s.name.c_str(), proj->root().string().c_str(), s.template_id.c_str(), s.engine_version.c_str(),
                s.startup_scene.c_str(), s.window_width, s.window_height, s.vsync ? "on" : "off");
    std::printf("script API:    %s (engine provides %s)\n", script::to_string(s.script_api).c_str(),
                script::to_string(script::kScriptApiVersion).c_str());
    std::printf("scenes:\n");
    for (const auto& sc : proj->scenes()) std::printf("  %s\n", sc.c_str());
    auto db = assets::AssetDatabase::open(proj->root());
    if (!db) return error(db.error().message);
    const auto recs = (*db)->records();
    std::printf("assets: %zu\n", recs.size());
    for (const auto& r : recs) {
        auto up = (*db)->is_up_to_date(r.uuid);
        std::printf("  %-8s %-40s %s\n", assets::to_string(r.kind), r.path.c_str(),
                    r.importer.empty() ? "" : (up && *up) ? "imported" : "needs import");
    }
    return 0;
}

// Texture UUID of `file` when it lies inside `project`'s assets folder (registering it), else nil.
Uuid project_texture(const std::string& project_dir, const fs::Path& file, std::string& note) {
    if (project_dir.empty()) {
        note = "no --project: the sheet's texture is unset; assign it in Studio or pass --project";
        return {};
    }
    auto proj = project::Project::open(project_dir);
    if (!proj) {
        note = proj.error().message;
        return {};
    }
    auto db = assets::AssetDatabase::open(proj->root());
    if (!db) {
        note = db.error().message;
        return {};
    }
    std::error_code ec;
    const fs::Path rel = std::filesystem::relative(std::filesystem::absolute(file), std::filesystem::absolute((*db)->assets_dir()), ec);
    if (const std::string r = rel.generic_string(); ec || r.empty() || r == ".." || r.starts_with("../")) { // ADR-1395
        note = file.string() + " is not inside the project's assets folder; the sheet's texture is unset";
        return {};
    }
    const assets::AssetRecord* rec = (*db)->find_path(rel.generic_string());
    if (!rec || rec->kind != assets::AssetKind::Texture) {
        note = rel.generic_string() + " is not a texture asset of the project";
        return {};
    }
    return rec->uuid;
}

int cmd_sprites(const std::vector<std::string>& a) {
    cli::Parser p("gamut sprites", "Pack images into a sprite atlas, or turn an Aseprite/TexturePacker JSON export into a .vsheet");
    p.positional("action", "pack | import", true)
        .positional("input", "pack: a folder of images; import: the exported .json", true)
        .option("out", "pack: the atlas .png (a .vsheet is written next to it); import: the .vsheet to write")
        .option("project", "project folder: the sheet references the atlas/image as a project texture")
        .option("padding", "pack: pixels between frames", "2")
        .option("max-size", "pack: largest atlas side in pixels", "4096")
        .option("ppu", "pixels per unit: > 0 sizes each Sprite frame from its pixels", "0")
        .option("fps", "pack: rate of the generated clips", "10")
        .flag("no-extrude", "pack: leave the padding transparent instead of repeating edge pixels");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    const std::string action = p.get("action");
    const fs::Path input(p.get("input"));
    if (!p.has("out") || p.get("out").empty()) return error("--out is required");
    const fs::Path out(p.get("out"));
    const auto ppu = static_cast<float>(p.get_number("ppu", 0));
    std::string note;
    if (action == "pack") {
        if (!std::filesystem::is_directory(input)) return error(input.string() + " is not a folder");
        if (out.extension() != ".png") return error("--out must be a .png");
        std::vector<fs::Path> files;
        for (const auto& entry : std::filesystem::directory_iterator(input)) {
            if (!entry.is_regular_file()) continue;
            std::string ext = entry.path().extension().string();
            std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".tga" && ext != ".bmp" && ext != ".webp" && ext != ".ktx2") continue;
            std::error_code ec;
            if (std::filesystem::exists(out) && std::filesystem::equivalent(entry.path(), out, ec)) continue;
            files.push_back(entry.path());
        }
        std::ranges::sort(files);
        if (files.empty()) return error("no images in " + input.string());
        std::vector<assets::AtlasInput> inputs;
        for (const auto& f : files) {
            auto img = render::load_image(f);
            if (!img) return error(f.string() + ": " + img.error().message);
            inputs.push_back({f.stem().string(), std::move(*img)});
        }
        assets::AtlasPackOptions o;
        o.padding = static_cast<std::uint32_t>(std::clamp(p.get_number("padding", 2), 0.0, 64.0));
        o.max_size = static_cast<std::uint32_t>(std::clamp(p.get_number("max-size", 4096), 1.0, 16384.0));
        o.pixels_per_unit = ppu;
        o.fps = static_cast<float>(p.get_number("fps", 10));
        o.extrude = !p.has("no-extrude");
        auto atlas = assets::pack_sprite_atlas(inputs, o);
        if (!atlas) return error(atlas.error().message);
        if (auto st = render::save_png(out, atlas->image); !st) return error(st.error().message);
        atlas->sheet.texture = project_texture(p.get("project"), out, note);
        fs::Path sheet_path = out;
        sheet_path.replace_extension(animation::kSpriteSheetExtension);
        if (auto st = animation::save_sprite_sheet_file(sheet_path, atlas->sheet); !st) return error(st.error().message);
        std::printf("packed %zu images into %s (%ux%u) and %s: %zu clips\n", inputs.size(), out.string().c_str(), atlas->image.width,
                    atlas->image.height, sheet_path.string().c_str(), atlas->sheet.clips.size());
    } else if (action == "import") {
        if (out.extension() != animation::kSpriteSheetExtension) return error("--out must be a .vsheet");
        auto text = fs::read_text(input, 64ull << 20);
        if (!text) return error(text.error().message);
        auto doc = json::parse(*text);
        if (!doc) return error(input.string() + ": " + doc.error().message);
        animation::AtlasImportOptions io;
        io.pixels_per_unit = ppu;
        animation::AtlasImportReport report;
        auto sheet = animation::import_atlas_json(*doc, Uuid{}, io, &report);
        if (!sheet) return error(input.string() + ": " + sheet.error().message);
        if (!report.image.empty()) sheet->texture = project_texture(p.get("project"), input.parent_path() / report.image, note);
        for (const auto& w : report.warnings) std::printf("warning: %s\n", w.c_str());
        if (report.slices > 0)
            std::printf("slices: %u read, %u frame pivots, %u named regions\n", report.slices, report.slice_pivots, report.slice_regions);
        if (auto st = animation::save_sprite_sheet_file(out, *sheet); !st) return error(st.error().message);
        std::printf("imported %zu frames and %zu clips (%s) into %s\n", sheet->frames.size(), sheet->clips.size(), report.source.c_str(),
                    out.string().c_str());
    } else {
        return error("unknown action '" + action + "' (pack or import)\n" + p.help());
    }
    if (!note.empty()) std::printf("note: %s\n", note.c_str());
    return 0;
}

// `gamut tilemap import` (ADR-2694): a Tiled JSON map inside a project's assets folder becomes
// .vtileset files next to its images and a .vprefab with one Tilemap per layer.
int cmd_tilemap(const std::vector<std::string>& a) {
    cli::Parser p("gamut tilemap", "Import a Tiled JSON map (.tmj) into a project as tile sets and a tilemap prefab");
    p.positional("action", "import", true)
        .positional("map", "the .tmj, inside the project's assets folder", true)
        .option("project", "project folder")
        .option("out", "the .vprefab to write, relative to the project (default: next to the map)")
        .option("ppu", "pixels per world unit (0: one unit per tile)", "0")
        .flag("json", "print a JSON summary");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    if (p.get("action") != "import") return error("unknown action '" + p.get("action") + "' (import)\n" + p.help());
    if (!p.has("project") || p.get("project").empty()) return error("--project is required");
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    auto db = assets::AssetDatabase::open(proj->root());
    if (!db) return error(db.error().message);
    // The map may be given relative to the working directory or to the project.
    std::string map = p.get("map");
    std::error_code ec;
    if (const fs::Path rel = std::filesystem::relative(std::filesystem::absolute(map), std::filesystem::absolute((*db)->assets_dir()), ec);
        !ec && std::filesystem::exists(map) && !rel.empty() && !rel.generic_string().starts_with(".."))
        map = rel.generic_string();
    assets::TiledProjectOptions o;
    o.pixels_per_unit = static_cast<float>(p.get_number("ppu", 0));
    if (p.has("out")) o.prefab = p.get("out");
    auto r = assets::import_tiled_project_map(**db, map, o);
    if (!r) return error(r.error().message);
    if (p.has("json")) {
        json::Value v = json::Value::object();
        v.set("prefab", r->prefab_path);
        v.set("prefab_uuid", r->prefab.to_string());
        json::Value ts = json::Value::array();
        for (const auto& t : r->tilesets) ts.push(t);
        v.set("tilesets", std::move(ts));
        v.set("layers", static_cast<std::uint64_t>(r->layers));
        v.set("cells", static_cast<std::uint64_t>(r->cells));
        json::Value w = json::Value::array();
        for (const auto& line : r->warnings) w.push(line);
        v.set("warnings", std::move(w));
        std::printf("%s\n", json::stringify(v).c_str());
        return 0;
    }
    for (const auto& w : r->warnings) std::printf("warning: %s\n", w.c_str());
    std::printf("imported %zu layers (%zu tiles) and %zu tile sets into %s\n", r->layers, r->cells, r->tilesets.size(),
                r->prefab_path.c_str());
    return 0;
}

int cmd_import(const std::vector<std::string>& a) {
    cli::Parser p("gamut import", "Import changed assets");
    p.positional("project", "project folder", true);
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    assets::RefreshReport refresh;
    auto db = assets::AssetDatabase::open(proj->root(), &refresh);
    if (!db) return error(db.error().message);
    for (const auto& s : refresh.added) std::printf("new asset: %s\n", s.c_str());
    for (const auto& s : refresh.errors) std::printf("metadata error: %s\n", s.c_str());
    jobs::JobSystem jobs;
    const auto r = (*db)->import_all(&jobs);
    for (const auto& m : r.messages) std::printf("%s\n", m.c_str());
    std::printf("%zu imported, %zu up to date, %zu failed\n", r.imported, r.up_to_date, r.failed);
    return r.failed || !refresh.errors.empty() ? 1 : 0;
}

// Remote profiling without Studio (ADR-0964): connect to a player started with --profile-port
// and print (or save) its frame reports.
int cmd_profile_watch(const std::vector<std::string>& a) {
    cli::Parser p("gamut profile-watch", "Watch the live frame report of a player started with --profile-port");
    p.positional("address", "player host[:port] (default port 27961)", true)
        .option("seconds", "stop after this long (0 = until the player exits)", "0")
        .option("out", "write the last report (the --profile JSON format) to this file at exit")
        .option("password", "the player's profile password (or set GAMUT_PROFILE_PASSWORD)")
        .flag("quiet", "do not print each report");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    std::string host = p.get("address");
    std::uint16_t port = net::kDefaultProfilePort;
    if (const auto colon = host.rfind(':'); colon != std::string::npos) {
        port = static_cast<std::uint16_t>(std::strtoul(host.c_str() + colon + 1, nullptr, 10));
        host.resize(colon);
    }
    if (port == 0) return error("bad port in '" + p.get("address") + "'");
    auto client = net::ProfileClient::connect(host.empty() ? "127.0.0.1" : host, port, nullptr, p.has("password") ? p.get("password") : std::string());
    if (!client) return error(client.error().message);
    const double seconds = p.get_number("seconds", 0);
    const bool quiet = p.has("quiet");
    const auto start = std::chrono::steady_clock::now();
    std::uint64_t shown = 0;
    bool announced = false;
    for (;;) {
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        (*client)->update(now);
        if ((*client)->connected() && !announced) {
            announced = true;
            std::printf("connected: %s\n", (*client)->target().c_str());
        }
        if (!(*client)->status().empty() && !(*client)->connected()) {
            std::printf("%s\n", (*client)->status().c_str());
            break;
        }
        if (!quiet && (*client)->reports_received() > shown && (*client)->latest()) {
            shown = (*client)->reports_received();
            const auto& r = *(*client)->latest();
            std::printf("frame %.2f ms  p50 %.2f  p95 %.2f  p99 %.2f  max %.2f over %zu", r.last_ms, r.p50_ms, r.p95_ms, r.p99_ms,
                        r.max_ms, r.frames);
            if (r.gpu_frames > 0) std::printf("  gpu %.2f ms", r.gpu_mean_ms);
            if (!r.scopes.empty()) std::printf("  top %s %.2f ms", r.scopes.front().name.c_str(), r.scopes.front().mean_ms);
            std::printf("\n");
            std::fflush(stdout);
        }
        if (seconds > 0 && now >= seconds) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (const std::string out = p.get("out"); !out.empty()) {
        if (!(*client)->latest()) return error("no report was received");
        if (auto st = fs::write_text_atomic(out, profiler::report_json(*(*client)->latest())); !st) return error(st.error().message);
    }
    std::printf("%llu reports\n", static_cast<unsigned long long>((*client)->reports_received()));
    return (*client)->reports_received() > 0 ? 0 : 1;
}

int cmd_face_listen(const std::vector<std::string>& a) {
    cli::Parser p("gamut face-listen", "Receive and record a Live Link Face stream (iPhone app, packet version 6; ADR-1162)");
    p.option("port", "UDP port to listen on (the app's target port)", "11111")
        .option("seconds", "stop after this long (0 = until Ctrl+C or --frames)", "0")
        .option("frames", "stop after this many recorded frames (0 = no limit)", "0")
        .option("subject", "record only this subject name (default: the first one heard)")
        .option("out", "write the take as a Live Link Face CSV (gamut body --face reads it)")
        .flag("smooth", "One Euro smoothing of every channel before recording (ADR-1163)")
        .flag("quiet", "do not print a status line every second");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    const unsigned long port = std::strtoul(p.get("port").c_str(), nullptr, 10);
    if (port > 65535) return error("bad --port '" + p.get("port") + "'");
    std::string open_error;
    auto rx = anatomy::capture::LiveFaceReceiver::open({.port = static_cast<std::uint16_t>(port)}, &open_error);
    if (!rx) return error(open_error);
    std::printf("listening for Live Link Face on UDP port %u\n", unsigned(rx->port()));
    std::fflush(stdout);
    anatomy::capture::LiveFaceRecorder rec;
    rec.subject_filter = p.get("subject");
    std::optional<anatomy::capture::LiveFaceSmoother> smoother;
    if (p.has("smooth")) smoother.emplace();
    const double seconds = p.get_number("seconds", 0);
    const auto frame_limit = static_cast<std::size_t>(p.get_number("frames", 0));
    const bool quiet = p.has("quiet");
    const std::size_t jaw = [] {
        const auto names = anatomy::expression_names();
        return static_cast<std::size_t>(std::find(names.begin(), names.end(), "jawOpen") - names.begin());
    }();
    const auto start = std::chrono::steady_clock::now();
    double next_status = 1.0;
    std::vector<anatomy::capture::LiveFaceFrame> frames;
    std::size_t untracked = 0;
    float last_jaw = 0;
    for (;;) {
        frames.clear();
        rx->poll(frames);
        for (anatomy::capture::LiveFaceFrame& f : frames) {
            if (!f.tracked) {
                ++untracked;
                continue;
            }
            if (smoother) smoother->apply(f);
            if (rec.add(f) && jaw < f.weights.size()) last_jaw = f.weights[jaw];
        }
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (!quiet && now >= next_status) {
            next_status = now + 1.0;
            std::printf("%.0f s: %zu frames from '%s', %zu dropped, %zu without a face, %llu bad packets, jawOpen %.2f\n", now,
                        rec.frames(), rec.subject().c_str(), rec.dropped(), untracked,
                        static_cast<unsigned long long>(rx->rejected()), double(last_jaw));
            if (rx->rejected() > 0 && !rx->last_error().empty()) std::printf("  last bad packet: %s\n", rx->last_error().c_str());
            std::fflush(stdout);
        }
        if (seconds > 0 && now >= seconds) break;
        if (frame_limit > 0 && rec.frames() >= frame_limit) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (const std::string out = p.get("out"); !out.empty()) {
        if (rec.frames() == 0) return error("no face frames were received");
        if (auto st = fs::write_text_atomic(out, rec.csv()); !st) return error(st.error().message);
        std::printf("wrote %s\n", out.c_str());
    }
    std::printf("%zu frames recorded\n", rec.frames());
    return rec.frames() > 0 ? 0 : 1;
}

int cmd_run(const std::vector<std::string>& all) {
    // "+set name value" console variable overrides (ADR-0513) go to the player, not the parser.
    std::vector<std::string> a, cvar_args;
    for (std::size_t i = 0; i < all.size(); ++i) {
        if (all[i] == "+set" && i + 2 < all.size()) {
            cvar_args.insert(cvar_args.end(), {all[i], all[i + 1], all[i + 2]});
            i += 2;
        } else {
            a.push_back(all[i]);
        }
    }
    cli::Parser p("gamut run", "Play a project");
    p.positional("project", "project folder", true)
        .option("scene", "project-relative scene (default: startup scene)")
        .option("frames", "exit after N frames (deterministic 1/60 s steps)", "0")
        .option("screenshot", "write the last frame to this PNG (with --frames)")
        .option("capture-dir", "write frames to DIR/frame_NNNNN.png for `gamut compare` (with --frames)")
        .option("capture-every", "with --capture-dir: write every Nth frame", "1")
        .flag("capture-hdr", "with --capture-dir: also write the pre-tone-map colour as DIR/frame_NNNNN.hdr for HDR-FLIP")
        .option("keys", "with --frames: press keys at given frames, e.g. Space@5,D@20-120 (tap Space at frame 5, hold D for frames 20-119)")
        .option("video", "record the run to a video file (.mp4, .webm, .mov, .mkv, .gif) with ffmpeg, game audio included (with --frames)")
        .option("video-fps", "with --video: frames per second, a divisor of 60", "60")
        .option("render-report", "write the rendering path of the last frame (features, reason codes) as JSON; prints it too")
        .option("width", "window width (default: project setting)", "0")
        .option("height", "window height (default: project setting)", "0")
        .option("quality", "rendering quality: low, medium, high, ultra or auto (from the GPU and RAM; default: project setting)")
        .option("locale", "start in this locale, e.g. fr or pt-BR (a table in assets/localization; default: project default_locale)")
        .flag("pseudo-locale", "play with pseudo-localized text (accented, ~30% longer, in [brackets]) to find untranslated and clipped text")
        .option("hdr", "HDR scene colour: compact (R11G11B10F), full (RGBA16F) or auto (compact on phones and Low/Medium)", "auto")
        .option("fp16", "half-precision shading: on, off or auto (on for phones and Low/Medium where the GPU supports it)", "auto")
        .option("depth", "camera depth buffer: reversed (1 near, 0 far; float depth and [0, 1] clip depth only) or standard", "standard")
        .option("render-scale", "3D resolution scale 0.25..2, overriding the tier and project (e.g. 0.5 to test upscaling)")
        .option("taa", "temporal anti-aliasing and upscaling: on, off or auto (the tier's choice)", "auto")
        .option("reactive", "TAA reactive mask for particles, water and rain: on or off", "on")
        .option("msaa", "MSAA of the opaque pass without TAA: off, 2, 4, 8 or auto (the tier's choice)", "auto")
        .flag("fullscreen", "run fullscreen")
        .flag("xr", "also render to an OpenXR headset (Experimental; needs a GAMUT_SDL_PREVIEW build and a running runtime)")
        .option("xr-space", "XR tracking space: local (seated) or stage (room-scale)", "local")
        .option("preview-textures", "load textures as an export ships them: off or desktop (default: project rendering.preview_textures)")
        .flag("sync-assets", "load textures and models on first use instead of in the background")
        .flag("no-hot-reload", "do not reload scripts, textures, models and audio when their files change")
        .flag("no-console", "turn off the in-game developer console (backquote key)")
        .flag("strict", "exit with code 3 if any script raised an error")
        .option("connect", "join a `gamut serve` server at host[:port]")
        .flag("host", "host a multiplayer session and play in it (listen server)")
        .option("port", "with --host: UDP port to listen on", std::to_string(net::kDefaultPort))
        .option("max-clients", "with --host: players who may join", "8")
        .option("key", "with --host: secret key file, created if missing (default: <project>/.gamut/server.key)")
        .option("name", "player name shown to others when connected", "player")
        .option("server-key", "with --connect: refuse servers whose public key differs (printed by `gamut serve`)")
        .option("password", "with --connect: password of a protected server; with --host: require it")
        .option("pack-key", "exported game: required game.vpak signer (hex; default: export.json signing_public_key)")
        .flag("insecure", "no encryption: join a server started with --insecure, or host one")
        .option("conditions", "emulate a bad link, e.g. latency=80,jitter=10,loss=0.05 or profile=poor (lan, good, average, poor, terrible); also duplicate=, reorder=, reorder_ms=, bandwidth=, seed=")
        .option("saves", "save games folder (default: <project>/.gamut/saves)")
        .option("record", "record input, frame times and state digests to this .vcapture file")
        .option("replay", "replay a .vcapture file (exit 5 if the game state diverges)")
        .option("profile", "write frame-time percentiles and per-scope timings (JSON) to this file at exit")
        .option("trace", "write a Chrome/Perfetto trace of the first 600 frames to this file")
        .option("profile-port", "stream live frame reports to Studio's Profiler on this UDP port (27961 is the default Studio uses), 0 = off", "0")
        .option("profile-password", "require this password from profilers and encrypt the link (or set GAMUT_PROFILE_PASSWORD)")
        .option("seed", "script random seed (math.random); default: fixed with --frames, time-based otherwise", "0");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    player::PlayerOptions o;
    o.cvar_args = cvar_args;
    o.random_seed = static_cast<std::uint64_t>(p.get_number("seed", 0));
    o.profile = p.get("profile");
    o.trace = p.get("trace");
    o.profile_port = static_cast<std::uint16_t>(p.get_number("profile-port", 0));
    if (p.has("profile-password")) o.profile_password = p.get("profile-password");
    o.record = p.get("record");
    o.replay = p.get("replay");
    o.connect = p.get("connect");
    o.player_name = p.get("name");
    o.net_conditions = p.get("conditions");
    o.server_key = p.get("server-key");
    o.pack_key = p.get("pack-key");
    o.net_password = p.get("password");
    o.insecure = p.has("insecure");
    o.host = p.has("host");
    o.host_port = static_cast<std::uint16_t>(p.get_number("port", net::kDefaultPort));
    o.max_clients = static_cast<std::uint16_t>(p.get_number("max-clients", 8));
    o.host_key = p.get("key");
    o.project = p.get("project");
    o.scene = p.get("scene");
    o.max_frames = static_cast<std::uint64_t>(p.get_number("frames", 0));
    o.screenshot = p.get("screenshot");
    o.capture_dir = p.get("capture-dir");
    o.capture_every = static_cast<std::uint32_t>(std::max(1.0, p.get_number("capture-every", 1)));
    o.capture_hdr = p.has("capture-hdr");
    if (p.has("keys")) {
        auto keys = player::parse_scripted_keys(p.get("keys"));
        if (!keys) return error(keys.error().message);
        o.scripted_keys = std::move(*keys);
    }
    if (!o.capture_dir.empty() && !o.max_frames) return error("--capture-dir needs --frames");
    if (o.capture_hdr && o.capture_dir.empty()) return error("--capture-hdr needs --capture-dir");
    o.video = p.get("video");
    o.video_fps = static_cast<std::uint32_t>(std::max(0.0, p.get_number("video-fps", 60)));
    if (!o.video.empty() && !o.max_frames) return error("--video needs --frames (seconds x 60)");
    o.width = static_cast<int>(p.get_number("width", 0));
    o.height = static_cast<int>(p.get_number("height", 0));
    o.fullscreen = p.has("fullscreen");
    o.xr = p.has("xr");
    o.xr_space = p.get("xr-space");
    if (o.xr_space != "local" && o.xr_space != "stage") return error("--xr-space must be local or stage");
    o.hot_reload = !p.has("no-hot-reload");
    if (p.has("no-console")) o.console = false;
    o.async_assets = !p.has("sync-assets");
    o.quality = p.get("quality");
    o.locale = p.get("locale");
    if (p.has("pseudo-locale")) {
        if (!o.locale.empty()) return error("choose either --locale or --pseudo-locale");
        o.locale = std::string(gameui::kPseudoLocale);
    }
    o.preview_textures = p.get("preview-textures");
    if (!o.preview_textures.empty() && o.preview_textures != "off" && o.preview_textures != "desktop")
        return error("--preview-textures must be off or desktop");
    if (const std::string hdr = p.get("hdr"); hdr == "compact") o.compact_hdr = true;
    else if (hdr == "full") o.compact_hdr = false;
    else if (hdr != "auto") return error("--hdr must be compact, full or auto");
    if (const std::string fp16 = p.get("fp16"); fp16 == "on") o.half_precision = true;
    else if (fp16 == "off") o.half_precision = false;
    else if (fp16 != "auto") return error("--fp16 must be on, off or auto");
    if (const std::string depth = p.get("depth"); depth == "reversed") o.reversed_z = true;
    else if (depth != "standard") return error("--depth must be reversed or standard");
    if (p.has("render-scale")) {
        const double scale = p.get_number("render-scale", 0);
        if (!(scale >= 0.25 && scale <= 2.0)) return error("--render-scale must be between 0.25 and 2");
        o.render_scale = static_cast<float>(scale);
    }
    if (const std::string taa = p.get("taa"); taa == "on") o.taa = true;
    else if (taa == "off") o.taa = false;
    else if (taa != "auto") return error("--taa must be on, off or auto");
    if (const std::string reactive = p.get("reactive"); reactive == "off") o.reactive_mask = false;
    else if (reactive != "on") return error("--reactive must be on or off");
    if (const std::string msaa = p.get("msaa"); msaa == "off" || msaa == "1") o.msaa_samples = 1u;
    else if (msaa == "2" || msaa == "4" || msaa == "8") o.msaa_samples = static_cast<std::uint32_t>(std::stoul(msaa));
    else if (msaa != "auto") return error("--msaa must be off, 2, 4, 8 or auto");
    o.saves = p.get("saves");
    auto r = player::run(o);
    if (!r) return error(r.error().message);
    std::printf("ran %llu frames in %.2f s on %s at %s quality (%llu script errors)\n",
                static_cast<unsigned long long>(r->frames), r->seconds, r->backend.c_str(), r->quality.c_str(),
                static_cast<unsigned long long>(r->script_errors));
    std::printf("hdr: %s\n", r->hdr_format.c_str());
    if (!r->device_class.empty()) std::printf("device class: %s\n", r->device_class.c_str());
    if (!r->net_status.empty()) std::printf("net: %s\n", r->net_status.c_str());
    for (const std::string& l : r->layers) std::printf("layer: %s\n", l.c_str());
    if (o.xr)
        std::printf("xr: %llu frames to %s, %u controllers\n", static_cast<unsigned long long>(r->xr_frames), r->xr_system.c_str(),
                    r->xr_controllers);
    if (p.has("render-report")) {
        if (r->render_path.features.empty()) {
            std::printf("render path: the last frame was not a 3D view\n");
        } else {
            std::printf("%s", r->render_path.to_text().c_str());
            if (auto st = fs::write_text_atomic(p.get("render-report"), json::stringify(r->render_path.to_json(), true)); !st)
                return error(st.error().message);
        }
    }
    if (r->video_frames)
        std::printf("recorded %llu video frames (%.2f s) to %s\n", static_cast<unsigned long long>(r->video_frames),
                    static_cast<double>(r->frames) / 60.0, o.video.string().c_str());
    if (r->frames_captured)
        std::printf("captured %llu frames to %s\n", static_cast<unsigned long long>(r->frames_captured), o.capture_dir.string().c_str());
    if (r->hdr_frames_captured)
        std::printf("captured %llu HDR frames (pre-tone-map) to %s\n", static_cast<unsigned long long>(r->hdr_frames_captured),
                    o.capture_dir.string().c_str());
    if (r->assets_streamed) std::printf("assets: %llu streamed in the background\n", static_cast<unsigned long long>(r->assets_streamed));
    if (r->assets_reloaded) std::printf("hot reload: %zu assets reloaded\n", r->assets_reloaded);
    if (r->device_recoveries) std::printf("gpu: recovered from %u device loss(es)\n", r->device_recoveries);
    if (r->world_cell_loads)
        std::printf("world: %llu cells streamed in, up to %u active, up to %u HLOD proxies\n",
                    static_cast<unsigned long long>(r->world_cell_loads), r->world_cells_peak, r->world_hlod_peak);
    if (r->scene_loads)
        std::printf("scenes: %llu transitions, ended in %s\n", static_cast<unsigned long long>(r->scene_loads), r->final_scene.c_str());
    if (!o.record.empty()) std::printf("recorded capture: %s\n", o.record.string().c_str());
    if (!o.profile.empty() || !o.trace.empty()) {
        const auto& pr = r->profile;
        std::printf("frame time: mean %.2f ms, p50 %.2f, p95 %.2f, p99 %.2f, max %.2f over %zu frames\n", pr.mean_ms, pr.p50_ms,
                    pr.p95_ms, pr.p99_ms, pr.max_ms, pr.frames);
        for (std::size_t i = 0; i < pr.scopes.size() && i < 8; ++i)
            std::printf("  %-32s %7.3f ms (p95 %.3f)\n", pr.scopes[i].name.c_str(), pr.scopes[i].mean_ms, pr.scopes[i].p95_ms);
        if (!o.profile.empty()) std::printf("profile: %s\n", o.profile.string().c_str());
        if (!o.trace.empty()) std::printf("trace: %s\n", o.trace.string().c_str());
    }
    if (!o.replay.empty()) {
        if (!r->replay_mismatch.empty()) return (void)error("replay diverged at " + r->replay_mismatch), 5;
        std::printf("replay: %llu state digests match\n", static_cast<unsigned long long>(r->digests_checked));
    }
    return p.has("strict") && r->script_errors ? 3 : 0;
}

std::vector<std::string> split_list(const std::string& s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= s.size()) {
        const std::size_t c = s.find(',', start);
        const std::string item = s.substr(start, c == std::string::npos ? std::string::npos : c - start);
        if (!item.empty()) out.push_back(item);
        if (c == std::string::npos) break;
        start = c + 1;
    }
    return out;
}

// The game simulation of `gamut simulate` and `gamut serve`: gameplay, UI, scripts, physics,
// animation, particles, navigation and (device-less) audio on a scene, without a window or GPU.
struct Headless {
    std::optional<project::Project> proj;
    std::string scene_rel;
    scene::Scene scene;
    // Declared before the script host so plugins outlive the scripts that call them.
    std::unique_ptr<plugin::PluginManager> plugins;
    std::unique_ptr<script::ScriptHost> host;
    std::unique_ptr<physics::PhysicsWorld> physics_world;
    std::unique_ptr<assets::AssetDatabase> db;
    std::unique_ptr<procgen::ProceduralGraphSystem> procedural_graphs; // ADR-2697
    std::unique_ptr<animation::AnimationSystem> animations;
    std::unique_ptr<tilemap::TilemapSystem> tilemaps;
    std::unique_ptr<terrain::TerrainSystem> terrains;
    particles::ParticleSystem particle_system; // single-threaded like physics; identical either way
    navigation::NavigationSystem nav;
    std::unique_ptr<ai::AiSystem> ai_system;
    std::unique_ptr<sequencer::SequencerSystem> sequencer_system;
    std::unique_ptr<audio::AudioEngine> audio_engine;
    gameplay::ManualInput input;
    gameplay::Simulation sim;
    // World streaming (ADR-0090) as in the player's fixed-frame runs: cells load synchronously
    // around the streaming sources (the camera by default), so headless checks of an open world
    // see the same trees, rocks and colliders the game does.
    std::unique_ptr<world::WorldStreamer> streamer;
    bool world_changed = false;
    std::uint32_t peak_cells = 0;

    Status start_world() {
        streamer.reset();
        nav.set_streaming_extent(std::nullopt);
        std::string world_path;
        scene.world().each<world::WorldStreamingComponent>([&](const world::WorldStreamingComponent& w) {
            if (world_path.empty()) world_path = w.world;
        });
        if (world_path.empty()) return {};
        auto file = proj->resolve(world_path);
        if (!file) return std::move(file).error();
        auto desc = world::load_world_file(*file);
        if (!desc) return std::move(desc).error();
        // The navmesh tile grid covers every cell, so streaming swaps tiles only (ADR-2706).
        if (const math::Aabb box = world::world_extent(*desc); box.valid()) nav.set_streaming_extent(box);
        streamer = std::make_unique<world::WorldStreamer>(std::move(*desc), proj->root(), nullptr, world::Dependencies{},
                                                          stream_settings);
        return {};
    }
    // A dedicated server streams cells around every player character (ADR-0714) and keeps
    // entities the network already built.
    world::StreamerSettings stream_settings;
    std::vector<math::Vec3> extra_sources;
    bool camera_source{true}; // a dedicated server has no viewer: players are its sources
    void stream_world() {
        if (world_changed) {
            world_changed = false;
            if (auto st = start_world(); !st) std::fprintf(stderr, "world streaming: %s\n", st.error().message.c_str());
        }
        if (!streamer) return;
        scene.update_transforms();
        std::optional<math::Vec3> camera;
        scene.world().each<scene::CameraComponent, scene::WorldTransform>(
            [&](const scene::CameraComponent&, const scene::WorldTransform& t) {
                if (!camera) camera = t.matrix.transform_point({});
            });
        auto sources = world::gather_sources(scene, camera && camera_source ? &*camera : nullptr);
        for (const math::Vec3& p : extra_sources) sources.push_back(world::StreamingSource{p, 1.0f});
        streamer->update(scene, sources);
        peak_cells = std::max(peak_cells, streamer->stats().active);
    }

    Status open(const std::string& project_dir, const std::string& scene_arg, const std::string& saves = {},
                std::uint64_t random_seed = 0, bool debugger = false,
                std::unordered_map<std::string, std::string> virtual_modules = {}) {
        project::register_components();
        auto pr = project::Project::open(project_dir);
        if (!pr) return pr.error();
        proj.emplace(std::move(*pr));
        scene_rel = scene_arg.empty() ? proj->settings().startup_scene : scene_arg;
        auto path = scene_arg.empty() ? proj->startup_scene_path() : proj->resolve(scene_arg);
        if (!path) return path.error();
        if (auto st = scene.load_file(*path); !st) return st;
        script::HostOptions so;
        so.assets_root = proj->root() / "assets";
        so.input_map = proj->settings().input;
        so.save_version = proj->settings().save_version;
        so.default_locale = proj->settings().default_locale;
        so.script_api = proj->settings().script_api;
        so.save_directory = saves.empty() ? proj->dev_save_directory() : fs::Path(saves);
        so.random_seed = random_seed;
        so.debugger = debugger;
        so.project_root = proj->root();
        // procgen.evaluate Mesh Surface (ADR-2701); the asset database opens below.
        so.procedural_mesh_data = [this](scene::Scene& target, scene::Entity e, graph::ProceduralMesh& local) {
            return player::load_procedural_mesh(target, e, db.get(), local);
        };
        so.virtual_modules = std::move(virtual_modules);
        so.bridge_launcher = [project = &*proj, save_dir = so.save_directory](std::string_view name) {
            return project::bridge_launch(*project, name, save_dir);
        };
        so.on_scene_loaded = [this](scene::Scene&, std::string_view loaded) {
            scene_rel = std::string(loaded);
            world_changed = true;
            if (physics_world) physics_world->clear();
            if (audio_engine) audio_engine->stop_all();
        };
        plugins = std::make_unique<plugin::PluginManager>(plugin::HostOptions{.target = "player"});
        plugins->load_directory(proj->root() / "plugins");
        if (!plugins->function_names().empty()) {
            so.plugin_call = [pm = plugins.get()](std::string_view name, std::string_view args) { return pm->call(name, args); };
            so.plugin_has = [pm = plugins.get()](std::string_view name) { return pm->has_function(name); };
        }
        auto h = script::ScriptHost::create(so);
        if (!h) return h.error();
        host = std::move(*h);
        host->set_current_scene(scene_rel);
        auto pw = physics::PhysicsWorld::create(); // single-threaded: reproducible output
        if (!pw) return pw.error();
        physics_world = std::move(*pw);
        gameplay::add_builtin_systems(sim);
        gameui::add_ui_systems(sim);
        script::add_script_systems(sim, *host);
        physics::add_physics_systems(sim, *physics_world);
        particle_system.set_collider(runtime::physics_particle_collider(*physics_world));
        // Animation needs cooked models: open the asset database when the project has one.
        if (auto d = assets::AssetDatabase::open(proj->root())) db = std::move(*d);
        if (db) physics_world->set_mesh_provider(assets::collision_mesh_provider(*db));
        animations = std::make_unique<animation::AnimationSystem>(
            animation::AnimationSettings{.provider = db ? assets::animation_provider(*db) : animation::SetProvider{},
                                         .controllers = db ? animation::directory_loader(db->assets_dir()) : animation::ControllerLoader{},
                                         .sheets = db ? assets::sprite_sheet_provider(*db) : animation::SheetProvider{},
                                         .ground = runtime::physics_ground_probe(*physics_world)});
        animation::add_animation_systems(sim, *animations);
        tilemaps = std::make_unique<tilemap::TilemapSystem>(db ? assets::tileset_provider(*db) : tilemap::TilesetProvider{});
        tilemap::add_tilemap_systems(sim, *tilemaps);
        terrains = std::make_unique<terrain::TerrainSystem>(db ? assets::terrain_provider(*db) : terrain::TerrainProvider{});
        terrain::add_terrain_systems(sim, *terrains);
        particles::add_particle_systems(sim, particle_system);
        navigation::add_navigation_systems(sim, nav);
        ai_system = std::make_unique<ai::AiSystem>(db ? ai::directory_loader(db->assets_dir()) : ai::TreeLoader{});
        if (db) particle_system.set_update_graphs(particles::particle_graph_directory_loader(db->assets_dir()));
        if (db) gameui::set_style_sheet_loader(gameui::style_sheet_directory_loader(db->assets_dir())); // ADR-2513
        ai::add_ai_systems(sim, *ai_system);
        sequencer_system = std::make_unique<sequencer::SequencerSystem>(db ? sequencer::directory_loader(db->assets_dir()) : sequencer::SequenceLoader{});
        sequencer::add_sequencer_systems(sim, *sequencer_system);
        // Traffic runs headless as in the player, so traffic games simulate and test (ADR-2621).
        traffic::add_traffic_systems(sim, db ? traffic::directory_loader(db->assets_dir()) : traffic::NetworkLoader{});
        // ProceduralGraph components build their points as in the player (ADR-2697).
        procgen::add_procgen_systems(sim);
        procedural_graphs = std::make_unique<procgen::ProceduralGraphSystem>(
            player::game_procedural_graph_settings(db ? db->assets_dir() : proj->root() / "assets", db.get()));
        procgen::add_procedural_graph_systems(sim, *procedural_graphs);
        plugins->attach(sim);
        audio::EngineOptions ao; // mixed without a device so audio calls behave as in the game
        ao.assets_root = proj->root() / "assets";
        ao.null_device = true;
        auto ae = audio::AudioEngine::create(ao);
        if (!ae) return ae.error();
        audio_engine = std::move(*ae);
        audio::add_audio_systems(sim, *audio_engine);
        sim.input = &input;
        return start_world();
    }
    [[nodiscard]] std::string game_id() const { return net::make_game_id(proj->settings().name, scene_rel); }
};

// `gamut test` (ADR-0850): the project's Luau test cases and recorded sessions, each in a fresh
// headless copy of the game with every runtime system the player has.
class HeadlessTestSession final : public project::TestSession {
public:
    std::unique_ptr<Headless> hs = std::make_unique<Headless>();
    fs::Path saves;
    ~HeadlessTestSession() override {
        hs.reset();
        std::error_code ec;
        if (!saves.empty()) std::filesystem::remove_all(saves, ec);
    }
    scene::Scene& scene() override { return hs->scene; }
    script::ScriptHost& host() override { return *hs->host; }
    gameplay::Simulation& simulation() override { return hs->sim; }
    gameplay::ManualInput& input() override { return hs->input; }
    void after_tick() override { hs->stream_world(); }
};

int cmd_test(const std::vector<std::string>& a) {
    cli::Parser p("gamut test", "Run the project's tests: tests/**/*.test.luau cases and tests/**/*.vcapture replays");
    p.positional("project", "project folder", true)
        .option("filter", "only cases whose file::name contains this text, e.g. player or jump.test.luau::test_double")
        .option("file", "comma-separated project-relative test files to run (default: all under tests/)")
        .option("timeout", "frames a case may run before it fails (a file's T.timeout overrides it)", "600")
        .option("fps", "simulated frames per second, 1-1000 (a file's T.fps overrides it)", "60")
        .option("junit", "also write a JUnit XML report to this file (for CI test views)")
        .option("seed", "script random seed for every case (default: fixed, so runs repeat)", "0")
        .flag("json", "print one JSON object per result instead of text (the Studio Test Runner reads this)")
        .flag("list", "list the test cases without running them")
        .flag("stop-on-failure", "stop at the first failing case")
        .flag("allow-script-errors", "do not fail a case on errors raised by game scripts during it");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    project::register_components();
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    const fs::Path root = proj->root();
    const std::string project_dir = p.get("project");
    auto seed = static_cast<std::uint64_t>(p.get_number("seed", 0));
    if (!seed) seed = player::kFixedRunSeed;
    project::TestSessionFactory factory = [&](const project::TestSessionRequest& req)
        -> Result<std::unique_ptr<project::TestSession>> {
        auto s = std::make_unique<HeadlessTestSession>();
        // Each case gets its own empty save folder: saves written by one case never leak into the next.
        static std::uint64_t counter = 0;
        s->saves = std::filesystem::temp_directory_path() /
                   std::format("gamut_test_saves_{}_{}", static_cast<unsigned long long>(Uuid::generate().hi), ++counter);
        if (auto st = s->hs->open(project_dir, req.scene, s->saves.string(), req.seed ? req.seed : seed, false,
                                  req.virtual_modules);
            !st)
            return st.error();
        return std::unique_ptr<project::TestSession>(std::move(s));
    };
    const bool as_json = p.has("json");
    project::TestRunOptions o;
    o.filter = p.get("filter");
    o.files = split_list(p.get("file"));
    o.default_timeout_frames = std::max(1, static_cast<int>(p.get_number("timeout", 600)));
    o.frame_seconds = 1.0f / static_cast<float>(std::clamp(p.get_number("fps", 60), 1.0, 1000.0));
    o.stop_on_failure = p.has("stop-on-failure");
    o.allow_script_errors = p.has("allow-script-errors");
    if (p.has("list")) {
        std::size_t n = 0;
        for (const auto& f : project::discover_tests(root)) {
            if (!o.files.empty() && std::find(o.files.begin(), o.files.end(), f.path) == o.files.end()) continue;
            if (f.kind == project::TestFileKind::Capture) {
                const std::string name = fs::Path(f.path).filename().string();
                if (!o.filter.empty() && (f.path + "::" + name).find(o.filter) == std::string::npos) continue;
                std::printf("%s::%s\n", f.path.c_str(), name.c_str());
                ++n;
                continue;
            }
            auto list = project::list_test_cases(root, f.path, factory);
            if (!list) {
                std::fprintf(stderr, "%s: %s\n", f.path.c_str(), list.error().message.c_str());
                continue;
            }
            for (const auto& c : list->cases) {
                if (!o.filter.empty() && (f.path + "::" + c).find(o.filter) == std::string::npos) continue;
                std::printf("%s::%s\n", f.path.c_str(), c.c_str());
                ++n;
            }
        }
        if (!as_json) std::printf("%zu test cases\n", n);
        return 0;
    }
    project::TestObserver obs;
    obs.on_case_end = [&](const project::TestCaseResult& r) {
        if (as_json) {
            std::printf("%s\n", json::stringify(project::to_json(r), false).c_str());
        } else {
            const char* tag = r.status == project::TestStatus::Passed    ? "PASS"
                              : r.status == project::TestStatus::Failed  ? "FAIL"
                              : r.status == project::TestStatus::Skipped ? "SKIP"
                                                                         : "ERROR";
            std::printf("%-5s %s::%s (%llu frames, %.2f s)\n", tag, r.file.c_str(), r.name.c_str(),
                        static_cast<unsigned long long>(r.frames), r.seconds);
            if (r.status != project::TestStatus::Passed) {
                if (!r.location.empty()) std::printf("      %s:%d: %s\n", r.location.c_str(), r.line, r.message.c_str());
                else if (!r.message.empty()) std::printf("      %s\n", r.message.c_str());
                for (const auto& l : r.logs) std::printf("      log: %s\n", l.c_str());
            }
        }
        std::fflush(stdout);
    };
    auto run = project::run_tests(root, o, factory, obs);
    if (!run) return error(run.error().message);
    if (p.has("junit")) {
        const fs::Path out = p.get("junit");
        if (out.has_parent_path()) std::filesystem::create_directories(out.parent_path());
        if (auto st = fs::write_text_atomic(out, project::junit_xml(*run, proj->settings().name)); !st)
            return error(st.error().message);
    }
    if (!as_json) {
        if (run->results.empty()) std::printf("no tests: add tests/<name>.test.luau files or record tests/<name>.vcapture sessions\n");
        std::printf("%zu passed, %zu failed, %zu skipped, %zu errors in %.2f s\n", run->passed, run->failed, run->skipped,
                    run->errors, run->seconds);
    }
    return run->ok() ? 0 : 1;
}

std::atomic<bool> g_stop{false};
extern "C" void on_signal(int) { g_stop.store(true); }

// Paces a loop at `hz` against the wall clock; returns seconds since start.
struct Pacer {
    using Clock = std::chrono::steady_clock;
    Clock::time_point start = Clock::now();
    Clock::time_point next = start;
    double step;
    explicit Pacer(double hz) : step(1.0 / hz) {}
    void wait() {
        next += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(step));
        const auto now = Clock::now();
        if (next > now) std::this_thread::sleep_until(next);
        else if (now - next > std::chrono::milliseconds(250)) next = now; // fell far behind: do not spiral
    }
};

Result<std::unique_ptr<net::Transport>> condition(std::unique_ptr<net::Transport> t, const std::string& spec) {
    if (spec.empty()) return t;
    auto c = net::parse_conditions(spec);
    if (!c) return c.error();
    return net::with_conditions(std::move(t), *c);
}

// Clients encrypt unless --insecure; --server-key pins the server's public key.
Result<std::unique_ptr<net::Transport>> secure_client(std::unique_ptr<net::Transport> t, const cli::Parser& p) {
    if (p.has("insecure")) {
        if (p.has("password") || p.has("server-key")) return make_error(ErrorCode::InvalidArgument, "--password/--server-key need encryption; remove --insecure");
        return t;
    }
    net::SecureOptions so;
    if (p.has("server-key")) {
        auto k = net::key_from_hex(p.get("server-key"));
        if (!k) return make_error(ErrorCode::InvalidArgument, "--server-key: " + k.error().message);
        so.expected_server_key = *k;
    }
    so.password = p.get("password");
    return net::with_encryption(std::move(t), std::move(so));
}

void print_net(const net::NetContext& ctx) {
    const auto d = ctx.diagnostics();
    std::printf("net: %s (%s), %u clients, %u replicated entities, rtt %.1f ms, sent %.1f KB, received %.1f KB, "
                "snapshots %llu sent / %llu received (%llu delta), last snapshot %u bytes, %llu corrections, %llu rejected messages\n",
                d.status.c_str(), d.encrypted ? "encrypted" : "unencrypted", d.clients, d.entities, d.rtt_ms, static_cast<double>(d.bytes_sent) / 1024.0,
                static_cast<double>(d.bytes_received) / 1024.0, static_cast<unsigned long long>(d.snapshots_sent),
                static_cast<unsigned long long>(d.snapshots_received), static_cast<unsigned long long>(d.delta_snapshots), d.snapshot_bytes,
                static_cast<unsigned long long>(d.corrections), static_cast<unsigned long long>(d.rejected_messages));
}

// Runs a scene's gameplay and scripts at a fixed 1/60 s step without a window or GPU. Used for
// CI checks of game logic, simulation batch jobs and (with --connect) headless test clients.
int cmd_simulate(const std::vector<std::string>& a) {
    cli::Parser p("gamut simulate", "Run a scene's gameplay and scripts headless");
    p.positional("project", "project folder", true)
        .option("scene", "project-relative scene (default: startup scene)")
        .option("frames", "number of 1/60 s frames to run", "600")
        .option("hold", "comma-separated controls held for the whole run, e.g. D,Space or Pad.LeftX+,Pad.South")
        .option("print", "comma-separated entity names whose final position is printed")
        .option("save", "write the final scene state to this .vscene file")
        .option("saves", "save games folder for the save API (default: <project>/.gamut/saves)")
        .option("connect", "join a `gamut serve` server at host[:port] (runs in real time)")
        .option("name", "player name sent to the server", "player")
        .option("server-key", "with --connect: refuse servers whose public key differs (printed by `gamut serve`)")
        .option("password", "with --connect: password of a server started with --password")
        .flag("insecure", "with --connect: join a server started with --insecure (no encryption)")
        .option("conditions", "emulate a bad link, e.g. latency=80,jitter=10,loss=0.05,bandwidth=256 or profile=poor; also duplicate=, reorder=, reorder_ms=, seed=")
        .option("expect-players", "with --connect: exit 4 unless at least N players were seen", "0")
        .option("record", "record input, frame times and state digests to this .vcapture file")
        .option("replay", "replay a .vcapture file headless; exit 5 at the first diverging state digest")
        .option("take", "record a take: write the motion of the --take-entities to this .vseq sequence (ADR-2509)")
        .option("take-entities", "with --take: comma-separated entity names to record")
        .option("take-rate", "with --take: samples per second", "30")
        .option("seed", "script random seed (math.random) for this run (default: fixed, so runs repeat; time-based with --connect); recordings store it", "0");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    const bool recording = p.has("record"), replaying = p.has("replay");
    if ((recording || replaying) && p.has("connect")) return error("--record/--replay work offline only");
    if (recording && replaying) return error("choose either --record or --replay");
    std::optional<gameplay::Capture> capture;
    std::optional<gameplay::CaptureReplay> replay;
    gameplay::ReplayInput captured_input;
    std::uint64_t seed = static_cast<std::uint64_t>(p.get_number("seed", 0));
    if (replaying) {
        auto c = gameplay::Capture::load(p.get("replay"));
        if (!c) return error(c.error().message);
        capture = std::move(*c);
        seed = capture->seed;
    } else if (recording) {
        capture.emplace();
        if (!seed) seed = Random(static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())).next_u64() | 1;
        capture->seed = seed;
    } else if (!seed && !p.has("connect")) {
        seed = player::kFixedRunSeed; // fixed-step headless runs repeat exactly
    }
    auto hs = std::make_unique<Headless>();
    if (auto st = hs->open(p.get("project"), p.get("scene"), p.get("saves"), seed); !st) return error(st.error().message);
    if (replaying) {
        replay.emplace(*capture);
        hs->sim.input = &replay->input();
    } else if (recording) {
        capture->project = hs->proj->settings().name;
        capture->scene = hs->scene_rel;
        hs->sim.input = &captured_input;
    }
    for (const auto& k : split_list(p.get("hold"))) {
        auto b = gameplay::parse_binding(k);
        if (!b) return error("--hold: " + b.error().message);
        using Kind = gameplay::InputBinding::Kind;
        if (b->kind == Kind::Key) hs->input.set_key(k, true);
        else if (b->kind == Kind::Mouse) hs->input.set_mouse(b->index, true);
        else if (b->kind == Kind::GamepadButton) hs->input.set_gamepad_button(0, b->index, true);
        else hs->input.set_gamepad_axis(0, b->index, b->direction < 0 ? -1.0f : 1.0f);
    }

    std::unique_ptr<net::NetClient> client;
    if (p.has("connect")) {
        log::logger().add_sink(std::make_shared<log::ConsoleSink>(false));
        auto addr = net::parse_address(p.get("connect"));
        if (!addr) return error(addr.error().message);
        auto t = net::create_udp_transport({});
        if (!t) return error(t.error().message);
        auto tc = condition(std::move(*t), p.get("conditions"));
        if (!tc) return error(tc.error().message);
        auto ts = secure_client(std::move(*tc), p);
        if (!ts) return error(ts.error().message);
        net::ClientOptions co;
        co.host = addr->first;
        co.port = addr->second;
        co.name = p.get("name");
        co.game_id = hs->game_id();
        client = std::make_unique<net::NetClient>(std::move(*ts), co);
        client->install(hs->sim);
        std::signal(SIGINT, on_signal);
    }

    // Take recorder (ADR-2509): the named entities' motion becomes a sequence.
    std::optional<sequencer::TakeRecorder> take;
    if (p.has("take")) {
        const auto names = split_list(p.get("take-entities"));
        if (names.empty()) return error("--take needs --take-entities NAME[,NAME...]");
        const double rate = p.get_number("take-rate", 30);
        if (!(rate > 0 && rate <= 1000)) return error("--take-rate must be between 0 and 1000");
        take.emplace(sequencer::TakeOptions{.sample_rate = static_cast<float>(rate)});
        for (const auto& n : names) {
            const scene::Entity e = hs->scene.find_by_name(n);
            if (e.is_null()) return error("--take-entities: no entity named '" + n + "' in the scene");
            if (auto st = take->add(hs->scene, e); !st) return error(n + ": " + st.error().message);
        }
    }
    float take_time = 0.0f;
    if (take) take->capture(hs->scene, take_time);

    const auto frames = replaying ? static_cast<std::uint64_t>(capture->frames.size())
                                  : static_cast<std::uint64_t>(p.get_number("frames", 600));
    std::size_t most_players = 0;
    Pacer pacer(60.0);
    std::uint64_t f = 0;
    for (; f < frames && !g_stop.load(); ++f) {
        float dt = 1.0f / 60.0f;
        if (replaying) dt = replay->begin_tick();
        else if (recording) {
            const auto state = gameplay::sample_input(hs->input);
            capture->add_frame(state, dt);
            captured_input.set(state);
        }
        hs->sim.tick(hs->scene, dt);
        hs->input.end_frame();
        hs->stream_world();
        if (replaying && !replay->end_tick(hs->scene)) {
            ++f;
            break;
        }
        if (recording) {
            captured_input.end_frame();
            capture->after_tick(hs->scene);
        }
        if (take) {
            take_time += dt;
            take->capture(hs->scene, take_time);
        }
        if (client) {
            most_players = std::max(most_players, client->clients().size());
            if (client->failed()) break;
            pacer.wait();
        }
    }
    if (take) {
        const sequencer::Sequence seq = take->finish(hs->scene, take_time);
        std::size_t keys = 0;
        for (const auto& tr : seq.tracks) keys += tr.key_count();
        if (auto ws = fs::write_text_atomic(p.get("take"), json::stringify(seq.to_json())); !ws) return error(ws.error().message);
        std::printf("take: %zu track(s), %zu keys from %zu samples, %.2f s -> %s\n", seq.tracks.size(), keys, take->samples(),
                    static_cast<double>(seq.duration), p.get("take").c_str());
    }
    const auto& st = hs->host->stats();
    std::printf("simulated %llu frames (%.2f s game time): %zu entities, %zu script instances, %llu script errors\n",
                static_cast<unsigned long long>(f), hs->sim.time().time, hs->scene.world().alive_count(), st.instances,
                static_cast<unsigned long long>(st.errors));
    if (hs->streamer)
        std::printf("world: %u cells active, peak %u of %zu\n", hs->streamer->stats().active, hs->peak_cells,
                    hs->streamer->world().cells.size());
    for (const auto& e : hs->host->recent_errors()) std::fprintf(stderr, "script error: %s\n", e.c_str());
    if (!hs->plugins->statuses().empty()) {
        std::printf("plugins: %zu loaded\n", hs->plugins->loaded_count());
        for (const auto& ps : hs->plugins->statuses())
            if (ps.state != plugin::State::Loaded)
                std::fprintf(stderr, "plugin %s %s: %s\n", ps.name.c_str(), std::string(plugin::to_string(ps.state)).c_str(),
                             ps.error.c_str());
    }
    if (client) {
        print_net(*client);
        std::printf("net: client id %u, most players seen %zu\n", client->local_id(), most_players);
        for (const auto& c : client->clients()) {
            const auto score = c.player.is_null() ? json::Value{} : net::get_var(hs->scene, c.player, "score");
            std::printf("net: player %u '%s' score %s\n", c.id, c.name.c_str(), json::stringify(score, false).c_str());
        }
    }
    for (const auto& name : split_list(p.get("print"))) {
        const auto e = hs->scene.find_by_name(name);
        if (const auto* t = e != scene::kNullEntity ? hs->scene.world().get<scene::Transform>(e) : nullptr)
            std::printf("%s: %.3f %.3f %.3f\n", name.c_str(), t->position.x, t->position.y, t->position.z);
        else
            std::printf("%s: (not found)\n", name.c_str());
    }
    if (p.has("save"))
        if (auto s2 = hs->scene.save_file(p.get("save")); !s2) return error(s2.error().message);
    if (recording) {
        capture->finish(hs->scene);
        if (auto s2 = capture->save(p.get("record")); !s2) return error(s2.error().message);
        std::printf("recorded %zu frames, seed %016llx, %zu state digests -> %s\n", capture->frames.size(),
                    static_cast<unsigned long long>(seed), capture->digests.size(), p.get("record").c_str());
    }
    if (replaying) {
        if (replay->diverged()) return (void)error("replay diverged at " + replay->mismatch()), 5;
        std::printf("replay: %llu frames, %llu state digests match\n", static_cast<unsigned long long>(replay->frame()),
                    static_cast<unsigned long long>(replay->digests_checked()));
    }
    if (client) {
        const bool failed = client->failed();
        client->disconnect(hs->sim.time().time);
        if (failed) return (void)error("connection failed: " + client->diagnostics().status), 4;
        if (most_players < static_cast<std::size_t>(p.get_number("expect-players", 0)))
            return (void)error("expected at least " + p.get("expect-players") + " players, saw " + std::to_string(most_players)), 4;
    }
    return st.errors ? 3 : 0;
}

// Dedicated server: runs the scene headless in real time at 60 Hz and replicates it to clients.
int cmd_serve(const std::vector<std::string>& a) {
    cli::Parser p("gamut serve", "Host a multiplayer session (headless dedicated server)");
    p.positional("project", "project folder", true)
        .option("scene", "project-relative scene (default: startup scene)")
        .option("port", "UDP port to listen on", std::to_string(net::kDefaultPort))
        .option("bind", "local address to bind (default: all interfaces)")
        .option("max-clients", "maximum connected players", "8")
        .option("frames", "stop after N frames (0 = until Ctrl+C)", "0")
        .option("conditions", "emulate a bad link on every client, e.g. latency=80,loss=0.05 or profile=poor; also jitter=, duplicate=, reorder=, reorder_ms=, bandwidth=, seed=")
        .option("key", "server secret key file, created if missing (default: <project>/.gamut/server.key)")
        .option("password", "players must send this password (it travels encrypted)")
        .flag("insecure", "accept unencrypted clients only (no keys, no passwords); for trusted networks")
        .option("expect-clients", "exit 4 unless at least N clients joined", "0");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    log::logger().add_sink(std::make_shared<log::ConsoleSink>(false)); // joins, leaves, rejects
    auto hs = std::make_unique<Headless>();
    if (auto st = hs->open(p.get("project"), p.get("scene")); !st) return error(st.error().message);
    net::UdpOptions uo;
    uo.port = static_cast<std::uint16_t>(p.get_number("port", net::kDefaultPort));
    uo.bind_address = p.get("bind");
    const auto max_clients = static_cast<std::uint16_t>(p.get_number("max-clients", 8));
    uo.max_peers = max_clients + 4u; // room to tell extra peers the server is full
    auto t = net::create_udp_transport(uo);
    if (!t) return error(t.error().message);
    auto tc = condition(std::move(*t), p.get("conditions"));
    if (!tc) return error(tc.error().message);
    std::unique_ptr<net::Transport> transport = std::move(*tc);
    std::string key_line = "unencrypted (--insecure): only use on networks you trust";
    if (p.has("insecure")) {
        if (p.has("password")) return error("--password needs encryption; remove --insecure");
    } else {
        const fs::Path key_file = p.has("key") ? fs::Path(p.get("key")) : hs->proj->root() / ".gamut" / "server.key";
        auto kp = net::load_or_create_key(key_file);
        if (!kp) return error(kp.error().message);
        net::SecureOptions sec;
        sec.server_secret = kp->secret;
        sec.password = p.get("password");
        transport = net::with_encryption(std::move(transport), std::move(sec));
        key_line = "encrypted; server key " + net::key_to_hex(kp->public_key) + (p.has("password") ? " (password required)" : "");
    }
    net::ServerOptions so;
    so.game_id = hs->game_id();
    so.max_clients = max_clients;
    project::apply_network_settings(hs->proj->settings(), so);
    so.streamed = [](const scene::Scene& s, scene::Entity e) { return s.world().get<world::CellMember>(e) != nullptr; };
    net::NetServer server(std::move(transport), so);
    server.install(hs->sim);
    hs->sim.fixed_frames = true; // the shared network tick (ADR-2613)
    // Server-side world streaming (ADR-0714): the server simulates the cells its players are in,
    // so their colliders and networked entities exist where the clients see them.
    hs->stream_settings.skip_existing = true;
    hs->stream_settings.hlod = false; // a dedicated server draws nothing: no HLOD proxies (ADR-2452)
    hs->camera_source = false;
    if (auto st = hs->start_world(); !st) return error("world streaming: " + st.error().message);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::printf("serving '%s' (%s) on UDP port %u, up to %u players. Ctrl+C stops.\n",
                hs->proj->settings().name.c_str(), hs->scene_rel.c_str(), uo.port, max_clients);
    std::printf("%s\n", key_line.c_str());
    std::fflush(stdout);
    const auto frames = static_cast<std::uint64_t>(p.get_number("frames", 0));
    std::size_t most = 0;
    Pacer pacer(60.0);
    std::uint64_t f = 0;
    for (; (frames == 0 || f < frames) && !g_stop.load(); ++f) {
        hs->sim.tick(hs->scene, 1.0f / 60.0f);
        if (hs->streamer) {
            hs->extra_sources.clear();
            for (const net::ClientInfo& c : server.clients())
                if (!c.player.is_null() && hs->scene.world().alive(c.player))
                    hs->extra_sources.push_back(hs->scene.world_matrix(c.player).transform_point({}));
            hs->stream_world();
        }
        most = std::max(most, server.clients().size());
        if (f % (60 * 30) == 0 && f) print_net(server), std::fflush(stdout);
        pacer.wait();
    }
    server.shutdown(hs->sim.time().time);
    const auto& st = hs->host->stats();
    std::printf("served %llu frames (%.2f s): most players %zu, %llu script errors\n", static_cast<unsigned long long>(f),
                hs->sim.time().time, most, static_cast<unsigned long long>(st.errors));
    print_net(server);
    for (const auto& e : hs->host->recent_errors()) std::fprintf(stderr, "script error: %s\n", e.c_str());
    if (most < static_cast<std::size_t>(p.get_number("expect-clients", 0)))
        return (void)error("expected at least " + p.get("expect-clients") + " clients, saw " + std::to_string(most)), 4;
    return st.errors ? 3 : 0;
}

// Validates every scene (loads, no unknown components) and every script (syntax, module loads,
// referenced files exist); see gamut/player/validate.hpp. Exit 1 if anything is wrong.
int cmd_check(const std::vector<std::string>& a) {
    cli::Parser p("gamut check", "Validate scenes, prefabs, materials, shaders, sprite sheets, tile sets, animation controllers and scripts");
    p.positional("project", "project folder", true);
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    project::register_components();
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    auto report = player::validate_project(*proj);
    if (!report) return error(report.error().message);
    for (const player::Diagnostic& d : report->diagnostics) std::printf("%s\n", d.line().c_str());
    std::printf("%s\n", report->summary().c_str());
    return report->ok() ? 0 : 1;
}

// ADR-0416: collect every dialogue `#id` into the default locale's string table for translators.
int cmd_strings(const std::vector<std::string>& a) {
    cli::Parser p("gamut strings",
                  "List the dialogue #id keys (and speaker.<Name> keys) missing from the default locale's string table "
                  "and, with --write, add them with the screenplay text so translators have every line. Existing entries "
                  "are never changed. Exit 3 when keys are missing (without --write), 1 on errors");
    p.positional("project", "project folder", true)
        .flag("write", "add the missing keys to assets/localization/<default_locale>.vstrings")
        .flag("no-speakers", "do not add speaker.<Name> keys")
        .flag("assign-ids", "give every line and choice without an #id one (<file>.<section>.<n>); with --write the "
                            ".vdlg files are rewritten, adding only the tags");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    const fs::Path assets = proj->root() / "assets";
    std::vector<fs::Path> files;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(assets, ec); !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec))
        if (it->is_regular_file(ec) && it->path().extension() == ".vdlg") files.push_back(it->path());
    std::sort(files.begin(), files.end());
    std::vector<gameplay::DialogueString> strings;
    bool failed = false;
    std::size_t ids_assigned = 0;
    for (const fs::Path& f : files) {
        const std::string rel = std::filesystem::relative(f, assets, ec).generic_string();
        auto text = fs::read_text(f);
        if (text && p.has("assign-ids")) { // ADR-1175
            auto assigned = gameplay::assign_dialogue_ids(*text, gameplay::dialogue_id_prefix(f.stem().string()));
            if (!assigned) {
                std::fprintf(stderr, "gamut: %s: %s\n", rel.c_str(), assigned.error().message.c_str());
                failed = true;
                continue;
            }
            for (const gameplay::DialogueString& s : assigned->added)
                std::printf("%s %s:%u #id=%s\n", p.has("write") ? "tagged:" : "untagged:", rel.c_str(), s.line, s.id.c_str());
            ids_assigned += assigned->added.size();
            if (!assigned->added.empty()) {
                if (p.has("write")) {
                    if (auto st = fs::write_text_atomic(f, assigned->text); !st) return error(st.error().message);
                }
                *text = std::move(assigned->text); // list the table keys as they will be
            }
        }
        auto d = text ? gameplay::parse_dialogue(*text) : Result<gameplay::Dialogue>(std::move(text).error());
        if (!d) {
            std::fprintf(stderr, "gamut: %s: %s\n", rel.c_str(), d.error().message.c_str());
            failed = true;
            continue;
        }
        for (gameplay::DialogueString& s : gameplay::dialogue_strings(*d)) strings.push_back(std::move(s));
    }
    if (failed) return 1;
    const std::string locale = proj->settings().default_locale.empty() ? std::string("en") : proj->settings().default_locale;
    const fs::Path table = assets / "localization" / (locale + ".vstrings");
    std::string current;
    if (std::filesystem::exists(table, ec)) {
        auto text = fs::read_text(table);
        if (!text) return error(text.error().message);
        current = std::move(*text);
    }
    auto update = gameplay::add_dialogue_strings(current, strings, !p.has("no-speakers"));
    if (!update) return error("localization/" + locale + ".vstrings: " + update.error().message);
    for (const std::string& k : update->conflicts)
        std::printf("conflict: %s (part of the key is already a string in localization/%s.vstrings)\n", k.c_str(), locale.c_str());
    for (const std::string& k : update->added) std::printf("%s %s\n", p.has("write") ? "added:" : "missing:", k.c_str());
    std::printf("%zu dialogue file(s), %zu id(s), %zu %s\n", files.size(), strings.size(), update->added.size(),
                p.has("write") ? "added" : "missing");
    if (p.has("assign-ids"))
        std::printf("%zu line(s) and choice(s) %s\n", ids_assigned, p.has("write") ? "tagged with an #id" : "have no #id");
    if (!update->conflicts.empty()) return 1;
    if (update->added.empty()) return ids_assigned && !p.has("write") ? 3 : 0;
    if (!p.has("write")) return 3;
    std::filesystem::create_directories(table.parent_path(), ec);
    if (auto st = fs::write_text_atomic(table, update->text); !st) return error(st.error().message);
    return 0;
}

int cmd_strings_sheet(const std::vector<std::string>& a) {
    cli::Parser p("gamut strings-sheet",
                  "Exchange string tables with translators. The file extension picks the format: .csv is one sheet "
                  "with key,<locale>... rows for every assets/localization/*.vstrings; .po (gettext, .pot for a "
                  "template) and .xlf / .xliff (XLIFF 1.2; 2.0 is read too) hold one language, the default locale as "
                  "the source text. --import reads such a file and, with --write, adds and changes strings (empty cells "
                  "and untranslated or fuzzy entries never delete; new locales create tables). Exit 3 when an import "
                  "would change tables (without --write), 1 on errors");
    p.positional("project", "project folder", true)
        .option("export", "write the strings to this .csv, .po, .pot, .xlf or .xliff file")
        .option("import", "read this .csv, .po or .xlf / .xliff file")
        .option("locale", "PO / XLIFF: the target language to export, or to import as (default: the file's language)")
        .flag("write", "with --import: save the changed tables (default: report only)");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    if (p.get("export").empty() == p.get("import").empty()) return error("give exactly one of --export FILE or --import FILE");
    const std::string& exchange_file = p.get("export").empty() ? p.get("import") : p.get("export");
    const auto format = gameui::exchange_format_for(exchange_file);
    if (!format) return error(exchange_file + ": use a .csv, .po, .pot, .xlf or .xliff file");
    const std::string& locale_arg = p.get("locale");
    if (!locale_arg.empty() && !gameui::valid_locale_code(locale_arg)) return error("'" + locale_arg + "' is not a locale code");
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    const fs::Path dir = proj->root() / "assets" / std::string(gameui::kLocalizationFolder);
    const std::string def = proj->settings().default_locale.empty() ? std::string("en") : proj->settings().default_locale;
    // Locales: the default first, then every table file, sorted.
    std::vector<std::string> codes{def};
    std::error_code ec;
    for (const std::string& rel : fs::list_files(dir)) {
        const fs::Path f = dir / rel;
        if (rel.find('/') != std::string::npos || f.extension().string() != gameui::kStringTableExtension) continue;
        const std::string code = f.stem().string();
        if (code != def && gameui::valid_locale_code(code)) codes.push_back(code);
    }
    std::sort(codes.begin() + 1, codes.end());
    auto read_table = [&](const std::string& code) -> Result<std::string> {
        const fs::Path f = dir / (code + std::string(gameui::kStringTableExtension));
        if (!std::filesystem::exists(f, ec)) return std::string();
        return fs::read_text(f);
    };
    if (!p.get("export").empty()) {
        std::vector<gameui::StringTable> tables;
        tables.reserve(codes.size());
        std::vector<std::pair<std::string, const gameui::StringTable*>> cols;
        for (const std::string& code : codes) {
            auto text = read_table(code);
            if (!text) return error(std::format("localization/{}.vstrings: {}", code, text.error().message));
            gameui::StringTable t;
            if (!text->empty()) {
                auto parsed = gameui::StringTable::parse(*text);
                if (!parsed) return error(std::format("localization/{}.vstrings: {}", code, parsed.error().message));
                t = std::move(*parsed);
            }
            tables.push_back(std::move(t));
        }
        for (std::size_t i = 0; i < codes.size(); ++i) cols.emplace_back(codes[i], &tables[i]);
        const gameui::StringsSheet sheet = gameui::sheet_from_tables(cols);
        std::string out;
        std::string target;
        const bool pot = exchange_file.size() >= 4 && exchange_file.ends_with(".pot");
        if (*format == gameui::ExchangeFormat::Csv) {
            out = gameui::write_strings_csv(sheet);
        } else {
            // One target language: --locale, else the only translation the project has.
            if (!locale_arg.empty()) target = locale_arg;
            else if (codes.size() == 2) target = codes[1];
            else if (!pot)
                return error(codes.size() < 2 ? std::string("the project has no translation yet; give --locale for the new language")
                                              : std::string("the project has several translations; give --locale"));
            if (target == def) return error("--locale is the default locale, which is the source text");
            if (pot) target.clear();
            out = *format == gameui::ExchangeFormat::Po ? gameui::write_strings_po(sheet, def, target)
                                                         : gameui::write_strings_xliff(sheet, def, target);
        }
        if (auto st = fs::write_text_atomic(exchange_file, out); !st) return error(st.error().message);
        if (*format == gameui::ExchangeFormat::Csv)
            std::printf("%zu key(s) x %zu locale(s) written to %s\n", sheet.keys.size(), sheet.locales.size(), exchange_file.c_str());
        else
            std::printf("%zu key(s) (%s -> %s) written to %s\n", sheet.keys.size(), def.c_str(), target.empty() ? "template" : target.c_str(),
                        exchange_file.c_str());
        return 0;
    }
    auto csv = fs::read_text(p.get("import"));
    if (!csv) return error(csv.error().message);
    auto sheet = gameui::parse_strings_exchange(*format, *csv, locale_arg);
    if (!sheet) return error(p.get("import") + ": " + sheet.error().message);
    if (sheet->skipped > 0) std::printf("%zu untranslated or fuzzy entr%s not imported\n", sheet->skipped, sheet->skipped == 1 ? "y" : "ies");
    std::size_t pending = 0;
    std::vector<std::pair<fs::Path, std::string>> writes;
    for (const std::string& code : sheet->locales) {
        auto text = read_table(code);
        if (!text) return error(std::format("localization/{}.vstrings: {}", code, text.error().message));
        gameui::SheetImport rep;
        auto out = gameui::apply_strings_sheet(*text, *sheet, code, rep);
        if (!out) return error(std::format("localization/{}.vstrings: {}", code, out.error().message));
        std::printf("%s: %zu added, %zu changed, %zu unchanged%s\n", code.c_str(), rep.added, rep.changed, rep.unchanged,
                    text->empty() && rep.added > 0 ? " (new table)" : "");
        if (rep.added + rep.changed == 0) continue;
        pending += rep.added + rep.changed;
        writes.emplace_back(dir / (code + std::string(gameui::kStringTableExtension)), std::move(*out));
    }
    if (pending == 0) return 0;
    if (!p.has("write")) return 3;
    std::filesystem::create_directories(dir, ec);
    for (const auto& [path, text] : writes)
        if (auto st = fs::write_text_atomic(path, text); !st) return error(st.error().message);
    return 0;
}

int cmd_migrate(const std::vector<std::string>& a) {
    cli::Parser p("gamut migrate",
                  "Report project files written by an older Gamut (project, scenes, prefabs, worlds) and, with --write, "
                  "save them in the current format; each original is kept once as <file>.premigration. Exit 3 when "
                  "files need migrating (without --write), 1 when a file cannot be read or is from a newer Gamut");
    p.positional("project", "project folder", true).flag("write", "save upgraded files (default: report only)");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    const bool write = p.has("write");
    auto scan = player::migrate_project(p.get("project"), write);
    if (!scan) return error(scan.error().message);
    for (const auto& e : scan->entries) {
        if (!e.error.empty()) {
            std::printf("error: %s (%s): %s\n", e.file.c_str(), e.format.c_str(), e.error.c_str());
            continue;
        }
        std::printf("%s: %s %s v%u -> v%u\n", e.written ? "migrated" : "needs migration", e.file.c_str(), e.format.c_str(), e.from, e.to);
        for (const auto& n : e.notes) std::printf("    %s\n", n.c_str());
    }
    std::printf("%zu files scanned, %zu to migrate, %zu migrated, %zu errors\n", scan->scanned, scan->pending(),
                static_cast<std::size_t>(std::count_if(scan->entries.begin(), scan->entries.end(), [](const auto& e) { return e.written; })),
                scan->failures());
    if (scan->failures()) return 1;
    return scan->pending() ? 3 : 0;
}

// Frame files of a compare input: the file itself, or every file of a folder with `extension` in
// name order (a captured frame sequence).
Result<std::vector<fs::Path>> frame_files(const fs::Path& path, const char* extension) {
    std::vector<fs::Path> files;
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        for (const auto& e : std::filesystem::directory_iterator(path, ec))
            if (e.is_regular_file() && e.path().extension() == extension) files.push_back(e.path());
        std::sort(files.begin(), files.end());
        if (files.empty()) return make_error(ErrorCode::NotFound, std::string("no ") + extension + " files in " + path.string());
    } else {
        files.push_back(path);
    }
    return files;
}

// Loads one PNG, or every *.png of a folder in name order (a captured frame sequence).
Result<std::vector<std::pair<std::string, render::Image>>> load_frames(const fs::Path& path) {
    auto files = frame_files(path, ".png");
    if (!files) return files.error();
    std::vector<std::pair<std::string, render::Image>> out;
    for (const auto& f : *files) {
        auto img = render::load_image(f);
        if (!img) return make_error(img.error().code, f.string() + ": " + img.error().message);
        out.emplace_back(f.filename().string(), std::move(img).value());
    }
    return out;
}

// Loads one Radiance .hdr image, or every *.hdr of a folder in name order (ADR-1644).
Result<std::vector<std::pair<std::string, render::ImageF>>> load_hdr_frames(const fs::Path& path) {
    auto files = frame_files(path, ".hdr");
    if (!files) return files.error();
    std::vector<std::pair<std::string, render::ImageF>> out;
    for (const auto& f : *files) {
        auto img = render::load_image_hdr(f);
        if (!img) return make_error(img.error().code, f.string() + ": " + img.error().message);
        out.emplace_back(f.filename().string(), std::move(img).value());
    }
    return out;
}

// True when a compare input is a .hdr file or a folder holding .hdr frames and no .png frames.
bool is_hdr_input(const fs::Path& path) {
    std::error_code ec;
    if (!std::filesystem::is_directory(path, ec)) return path.extension() == ".hdr";
    bool hdr = false;
    for (const auto& e : std::filesystem::directory_iterator(path, ec)) {
        if (!e.is_regular_file()) continue;
        if (e.path().extension() == ".png") return false;
        if (e.path().extension() == ".hdr") hdr = true;
    }
    return hdr;
}

int cmd_photo(const std::vector<std::string>& a) {
    cli::Parser p("gamut photo",
                  "Build a textured, watertight 3D model from one photo. The front matches the photo\n"
                  "pixel for pixel; depth comes from silhouette inflation and shading relief, not from a network.");
    p.positional("image", "PNG, JPEG, TGA or BMP; a transparent background or a plain backdrop gives the best outline", true)
        .option("out", "output binary glTF (.glb) with the photo and normal map embedded")
        .option("resolution", "grid vertices along the longer side (16-2048)", "256")
        .option("width", "model size along the longer side, metres", "1")
        .option("inflation", "silhouette roundness: 1 round, 0 flat", "0.8")
        .option("detail", "shading relief depth, metres", "0.015")
        .option("detail-radius", "relief high-pass radius, fraction of the image", "0.02")
        .option("back-depth", "back thickness relative to the front", "0.6")
        .option("mask", "subject mask: auto, alpha, border, segment (graph cut) or none", "auto")
        .option("tolerance", "border mask: background colour tolerance 0-1", "0.12")
        .option("mask-png", "also write the subject mask to this PNG")
        .option("depth-png", "also write the depth preview to this PNG")
        .flag("invert-detail", "lit areas sink instead of rising")
        .flag("no-back", "front shell only (not closed)")
        .flag("no-normal-map", "skip the relief normal map")
        .flag("unlit", "show the photo's own shading instead of relighting it");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    if (!p.has("out")) return error("--out MODEL.glb is required\n" + p.help());
    auto photo = render::load_image(p.get("image"));
    if (!photo) return error(photo.error().message);
    assets::PhotoMeshSettings s;
    s.resolution = static_cast<std::uint32_t>(std::clamp(p.get_number("resolution", 256), 0.0, 1e6));
    s.width = static_cast<float>(p.get_number("width", 1));
    s.inflation = static_cast<float>(p.get_number("inflation", 0.8));
    s.detail = static_cast<float>(p.get_number("detail", 0.015));
    s.detail_radius = static_cast<float>(p.get_number("detail-radius", 0.02));
    s.back_depth = static_cast<float>(p.get_number("back-depth", 0.6));
    s.background_tolerance = static_cast<float>(p.get_number("tolerance", 0.12));
    const std::string mask = p.get("mask");
    if (mask == "auto") s.mask = assets::PhotoMask::Auto;
    else if (mask == "alpha") s.mask = assets::PhotoMask::Alpha;
    else if (mask == "border") s.mask = assets::PhotoMask::Border;
    else if (mask == "none") s.mask = assets::PhotoMask::None;
    else if (mask == "segment") s.mask = assets::PhotoMask::Segment;
    else return error("--mask must be auto, alpha, border, segment or none");
    s.invert_detail = p.has("invert-detail");
    s.back = !p.has("no-back");
    s.normal_map = !p.has("no-normal-map");
    s.unlit = p.has("unlit");
    s.name = fs::Path(p.get("out")).stem().string();
    if (s.name.empty()) s.name = "Photo";
    auto r = assets::photo_to_mesh(*photo, s);
    if (!r) return error(r.error().message);
    if (auto st = assets::save_textured_glb(r->model, p.get("out")); !st) return error(st.error().message);
    if (p.has("mask-png"))
        if (auto st = render::save_png(p.get("mask-png"), r->mask); !st) return error(st.error().message);
    if (p.has("depth-png"))
        if (auto st = render::save_png(p.get("depth-png"), r->depth); !st) return error(st.error().message);
    static constexpr const char* kMasks[] = {"auto", "alpha", "border", "none", "segment"};
    const auto& mesh = r->model.meshes[0].data;
    std::printf("%s: %ux%u photo, %s mask, %.1f%% subject, %ux%u grid, %zu vertices, %zu triangles, %zu LODs, depth %.3f m\n",
                p.get("out").c_str(), photo->width, photo->height, kMasks[static_cast<int>(r->mask_used)], 100.0 * r->coverage,
                r->grid_width, r->grid_height, mesh.vertices.size(), mesh.triangle_count(), mesh.lods.size(), r->max_depth);
    return 0;
}

int cmd_compare(const std::vector<std::string>& a) {
    cli::Parser p("gamut compare",
                  "Compare a rendered image or frame sequence with a reference (FLIP, SSIM, worst tile, temporal); "
                  "Radiance .hdr inputs use HDR-FLIP");
    p.positional("reference", "reference PNG or .hdr, or folder of frame PNGs or .hdr files", true)
        .positional("test", "test PNG or .hdr, or folder with the same frame names", true)
        .option("heatmap", "write the FLIP error map (magma) of the worst frame to this PNG")
        .option("json", "write all metrics as JSON to this file")
        .option("ppd", "viewing condition in pixels per degree (default: FLIP's 67, 0.7 m from a 4K 0.7 m monitor)", "0")
        .option("tile", "pooling tile size in pixels", "64")
        .option("threads", "worker threads (0 = all cores, 1 = single-threaded); results do not depend on it", "0")
        .option("start-exposure", "HDR: first exposure of the sweep in stops (default: from the reference's brightest pixel)")
        .option("stop-exposure", "HDR: last exposure of the sweep in stops (default: from the reference's median)")
        .option("exposures", "HDR: number of exposures evaluated (default: one per stop, at least 2, at most 32)", "0")
        .flag("hdr", "compare the .hdr frames of folders that also hold PNGs (e.g. gamut run --capture-hdr output)")
        .option("max-flip", "fail (exit 4) if a frame's mean FLIP is above this")
        .option("max-tile-flip", "fail if any tile's mean FLIP is above this")
        .option("min-ssim", "fail if a frame's SSIM is below this")
        .option("min-tile-ssim", "fail if any tile's SSIM is below this")
        .option("max-temporal", "fail if the frame-to-frame change differs from the reference's by more than this");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    render::CompareOptions co;
    co.pixels_per_degree = static_cast<float>(p.get_number("ppd", 0));
    co.tile = static_cast<std::uint32_t>(std::max(8.0, p.get_number("tile", 64)));
    co.keep_maps = p.has("heatmap");
    co.threads = static_cast<std::uint32_t>(std::clamp(p.get_number("threads", 0), 0.0, 256.0));
    if (p.has("start-exposure")) co.hdr_start_exposure = static_cast<float>(p.get_number("start-exposure", 0));
    if (p.has("stop-exposure")) co.hdr_stop_exposure = static_cast<float>(p.get_number("stop-exposure", 0));
    co.hdr_exposures = static_cast<std::uint32_t>(std::clamp(p.get_number("exposures", 0), 0.0, 1e6));
    const bool force_hdr = p.has("hdr");
    const bool hdr = force_hdr || is_hdr_input(p.get("reference"));
    if (!force_hdr && hdr != is_hdr_input(p.get("test")))
        return error("reference and test must both be .hdr or both be PNG (HDR-FLIP needs linear HDR frames on both sides)");
    std::vector<std::string> names, test_names;
    Result<render::SequenceComparison> r = make_error(ErrorCode::InvalidArgument, "no frames");
    if (hdr) {
        auto ref = load_hdr_frames(p.get("reference"));
        if (!ref) return error(ref.error().message);
        auto test = load_hdr_frames(p.get("test"));
        if (!test) return error(test.error().message);
        std::vector<render::ImageF> ri, ti;
        for (auto& [name, img] : *ref) names.push_back(name), ri.push_back(std::move(img));
        for (auto& [name, img] : *test) test_names.push_back(name), ti.push_back(std::move(img));
        if (ri.size() != ti.size()) return error(std::format("reference has {} frames, test has {}", ri.size(), ti.size()));
        if (ri.size() > 1)
            for (std::size_t i = 0; i < ri.size(); ++i)
                if (names[i] != test_names[i]) return error("frame names differ: " + names[i] + " vs " + test_names[i]);
        r = render::compare_sequences_hdr(ri, ti, co);
    } else {
        auto ref = load_frames(p.get("reference"));
        if (!ref) return error(ref.error().message);
        auto test = load_frames(p.get("test"));
        if (!test) return error(test.error().message);
        if (ref->size() != test->size()) return error(std::format("reference has {} frames, test has {}", ref->size(), test->size()));
        std::vector<render::Image> ri, ti;
        for (std::size_t i = 0; i < ref->size(); ++i) {
            if (ref->size() > 1 && (*ref)[i].first != (*test)[i].first)
                return error("frame names differ: " + (*ref)[i].first + " vs " + (*test)[i].first);
            names.push_back((*ref)[i].first);
            ri.push_back(std::move((*ref)[i].second));
            ti.push_back(std::move((*test)[i].second));
        }
        r = render::compare_sequences(ri, ti, co);
    }
    if (!r) return error(r.error().message);
    for (std::size_t i = 0; i < r->frames.size(); ++i) {
        const auto& f = r->frames[i];
        std::printf("%s: FLIP mean %.4f p95 %.4f max %.4f worst tile %.4f at %u,%u %ux%u | SSIM %.4f worst tile %.4f | PSNR %.2f dB | visible %.2f%%\n",
                    names[i].c_str(), f.flip_mean, f.flip_p95, f.flip_max, f.flip_worst_tile, f.worst_tile_x, f.worst_tile_y,
                    f.worst_tile_w, f.worst_tile_h, f.ssim, f.ssim_worst_tile, f.psnr, 100.0 * f.visible_fraction);
        if (f.hdr)
            std::printf("  HDR-FLIP over %u exposures from %.2f to %.2f stops, largest error at %.2f\n", f.exposures,
                        f.exposure_start, f.exposure_stop, f.worst_exposure);
    }
    if (r->frames.size() > 1)
        std::printf("sequence: %zu frames, FLIP mean %.4f, worst frame %s (%.4f), worst tile %.4f, temporal error %.5f (at %s)\n",
                    r->frames.size(), r->flip_mean, names[r->worst_frame].c_str(), r->flip_worst_frame, r->flip_worst_tile,
                    r->temporal_error, names[r->temporal_worst_frame].c_str());
    if (p.has("heatmap")) {
        if (auto st = render::save_png(p.get("heatmap"), render::flip_heatmap(r->frames[r->worst_frame])); !st)
            return error(st.error().message);
    }
    render::CompareLimits lim;
    const auto limit = [&](const char* name, double& out) {
        if (p.has(name)) out = p.get_number(name, -1);
    };
    limit("max-flip", lim.max_flip_mean);
    limit("max-tile-flip", lim.max_flip_tile);
    limit("min-ssim", lim.min_ssim);
    limit("min-tile-ssim", lim.min_ssim_tile);
    limit("max-temporal", lim.max_temporal);
    const auto failures = render::check_limits(*r, lim);
    if (p.has("json")) {
        auto root = json::Value::object();
        auto frames = json::Value::array();
        for (std::size_t i = 0; i < r->frames.size(); ++i) {
            const auto& f = r->frames[i];
            auto o = json::Value::object();
            o.set("name", names[i]);
            o.set("flip_mean", f.flip_mean);
            o.set("flip_p95", f.flip_p95);
            o.set("flip_max", f.flip_max);
            o.set("flip_worst_tile", f.flip_worst_tile);
            auto rect = json::Value::array();
            for (const auto v : {f.worst_tile_x, f.worst_tile_y, f.worst_tile_w, f.worst_tile_h}) rect.push(static_cast<double>(v));
            o.set("worst_tile_rect", std::move(rect));
            o.set("ssim", f.ssim);
            o.set("ssim_worst_tile", f.ssim_worst_tile);
            o.set("psnr", std::isinf(f.psnr) ? 999.0 : f.psnr);
            o.set("visible_fraction", f.visible_fraction);
            if (f.hdr) {
                o.set("exposure_start", static_cast<double>(f.exposure_start));
                o.set("exposure_stop", static_cast<double>(f.exposure_stop));
                o.set("exposures", static_cast<double>(f.exposures));
                o.set("worst_exposure", static_cast<double>(f.worst_exposure));
            }
            frames.push(std::move(o));
        }
        root.set("frames", std::move(frames));
        root.set("hdr", hdr);
        root.set("flip_mean", r->flip_mean);
        root.set("flip_worst_frame", r->flip_worst_frame);
        root.set("flip_worst_tile", r->flip_worst_tile);
        root.set("ssim_worst_tile", r->ssim_worst_tile);
        root.set("temporal_error", r->temporal_error);
        root.set("pixels_per_degree", static_cast<double>(co.pixels_per_degree > 0 ? co.pixels_per_degree
                                                                                       : render::pixels_per_degree(0.7f, 3840.0f, 0.7f)));
        auto fails = json::Value::array();
        for (const auto& f : failures) fails.push(f);
        root.set("failures", std::move(fails));
        root.set("pass", failures.empty());
        if (auto st = fs::write_text_atomic(p.get("json"), json::stringify(root, true)); !st) return error(st.error().message);
    }
    for (const auto& f : failures) std::fprintf(stderr, "gamut compare: outside tolerance: %s\n", f.c_str());
    return failures.empty() ? 0 : 4;
}

int cmd_export(const std::vector<std::string>& a) {
    cli::Parser p("gamut export", "Package a project into a runnable game folder (player + game/game.vpak)");
    p.positional("project", "project folder", true)
        .option("out", "output folder (created; must be empty or a previous export)", "")
        .option("name", "executable name (default: project name)", "")
        .option("player", "player executable to ship (default: gamut_player next to gamut); with --target web, the folder holding gamut_web.html/.js/.wasm (default: web/ next to gamut)", "")
        .option("target", "auto (desktop, or all with --pack-only), all (cooked cache as is), desktop (no ASTC), web (a folder for a web server: index.html + WebAssembly player)", "auto")
        .flag("pack-only", "write game/game.vpak and the manifest without copying the player")
        .option("bundle", "packaging: auto (a macOS .app on macOS, else a folder), app (macOS .app bundle), appimage (Linux, needs appimagetool) or none", "auto")
        .option("platform", "desktop OS to export for: auto (the --player's, else this one), windows, macos or linux; another OS needs --player built for it", "auto")
        .option("sign-key", "Ed25519 key file (`gamut pack keygen`) to sign game.vpak with; the shipped player then requires it (the key is written into the executable)", "")
        .option("sign-command", "command that code-signs the export once written, e.g. \"codesign --force --options runtime --sign ID {path}\" or \"signtool sign /fd sha256 /a {path}\" ({path}: the .app, AppImage or executable; {executable}; {output}); no shell", "")
        .option("notarize-command", "command run after --sign-command, e.g. \"xcrun notarytool submit {path}.zip --keychain-profile P --wait\"", "")
        .flag("dry-run-hooks", "print the sign and notarize commands instead of running them")
        .flag("no-compress", "store every entry raw (faster export, larger pack)")
        .flag("no-texture-compression", "ship 3D textures uncompressed (default: BC7; cached)")
        .flag("allow-over-budget", "export even when textures and models go over rendering.texture_budget_mb (a warning instead of an error)")
        .flag("no-shader-cache", "do not precompile shaders into game/shader_cache (players compile them on first launch)")
        .option("compression-level", "zstd level 1..19 (decoding speed does not depend on it)", "12")
        .option("preset", "use a saved export preset from <project>/export_presets.json (Studio: Export Game > Preset); --out still overrides its folder", "")
        .flag("list-presets", "print the project's export presets and exit");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    player::ExportOptions o;
    if (p.has("list-presets") || !p.get("preset").empty()) {
        fs::Path root = p.get("project");
        if (root.filename() == "gamut.project") root = root.parent_path();
        auto presets = player::load_export_presets(root);
        if (!presets) return error(presets.error().message);
        if (p.has("list-presets")) {
            if (presets->empty()) std::printf("no export presets (save one in Studio: File > Export Game > Save Preset)\n");
            for (const auto& pr : *presets)
                std::printf("%-24s %-8s %s%s\n", pr.name.c_str(), pr.target.c_str(), pr.output.c_str(),
                            validate_export_preset(pr).empty() ? "" : "  (incomplete)");
            return 0;
        }
        const player::ExportPreset* preset = player::find_export_preset(*presets, p.get("preset"));
        if (!preset) return error(std::format("no export preset named '{}' in {}", p.get("preset"), (root / player::kExportPresetsFile).string()));
        player::ExportPreset chosen = *preset;
        if (!p.get("out").empty()) chosen.output = std::filesystem::absolute(p.get("out")).string();
        auto opts = player::export_options_for(chosen, root);
        if (!opts) return error(opts.error().message);
        o = std::move(opts).value();
        o.player_executable = p.get("player");
    } else {
        if (p.get("out").empty()) return error("export needs --out DIR (or --preset NAME)");
        o.project = p.get("project");
        o.output = p.get("out");
        o.executable_name = p.get("name");
        o.player_executable = p.get("player");
        o.include_player = !p.has("pack-only");
        o.target = p.get("target");
        o.bundle = p.get("bundle");
        o.platform = p.get("platform");
        o.compress = !p.has("no-compress");
        o.compress_textures = !p.has("no-texture-compression");
        o.bake_shaders = !p.has("no-shader-cache");
        o.compression_level = static_cast<int>(p.get_number("compression-level", 12));
        if (o.compression_level < 1 || o.compression_level > 19) return error("--compression-level must be 1..19");
        o.signing_key = p.get("sign-key");
    }
    o.allow_over_texture_budget = p.has("allow-over-budget");
    for (const auto& [hook_flag, hook_args] : {std::pair<const char*, std::vector<std::string>*>{"sign-command", &o.sign_command},
                                     {"notarize-command", &o.notarize_command}}) {
        if (p.get(hook_flag).empty()) continue; // a preset's hooks stay unless the command line gives new ones
        auto args = player::split_command_line(p.get(hook_flag));
        if (!args) return error(std::format("--{}: {}", hook_flag, args.error().message));
        *hook_args = std::move(args).value();
    }
    o.dry_run_hooks = p.has("dry-run-hooks");
    auto r = player::export_game(o);
    if (!r) return error(r.error().message);
    for (const auto& w : r->warnings) std::printf("warning: %s\n", w.c_str());
    std::printf("exported %zu files (%zu cooked assets), pack %llu bytes: %s\n", r->files, r->cooked_assets,
                static_cast<unsigned long long>(r->pack_bytes), r->pack.string().c_str());
    if (r->target != "all")
        std::printf("target %s: cooked assets %llu -> %llu bytes\n", r->target.c_str(), static_cast<unsigned long long>(r->cooked_bytes_in),
                    static_cast<unsigned long long>(r->cooked_bytes_out));
    if (r->textures_compressed) std::printf("%zu textures block-compressed for the GPU\n", r->textures_compressed);
    if (r->baked_shaders) std::printf("%zu shaders precompiled into %s\n", r->baked_shaders, std::string(player::kShaderCacheFolder).c_str());
    std::printf("pack payload %llu bytes, %zu entries zstd-compressed\n", static_cast<unsigned long long>(r->payload_bytes),
                r->compressed_entries);
    if (!r->signer.empty()) std::printf("signed by %s%s\n", r->signer.c_str(), r->key_embedded ? " (key written into the executable)" : "");
    for (const auto& c : r->hook_commands) std::printf("%s%s\n", o.dry_run_hooks ? "would run: " : "ran: ", c.c_str());
    if (r->plugins) std::printf("exported %zu native plugin(s) to game/plugins\n", r->plugins);
    if (o.include_player && o.target != "web") std::printf("platform: %s\n", r->platform.c_str());
    if (!r->bundle.empty()) std::printf("package: %s\n", r->bundle.string().c_str());
    if (o.target == "web" && !r->executable.empty())
        std::printf("web page: %s\nserve the folder over http (for example `python3 -m http.server -d %s`) and open it in a browser\n",
                    r->executable.string().c_str(), o.output.string().c_str());
    else if (!r->executable.empty()) std::printf("run: %s\n", r->executable.string().c_str());
    return 0;
}

// Pack tools (ADR-0154): signing keys, full verification and listing of .vpak archives.
int cmd_pack(const std::vector<std::string>& a) {
    cli::Parser p("gamut pack", "keygen --out FILE: new Ed25519 signing key; verify PAK: check structure, signature and every "
                                 "entry digest; list PAK: entries with sizes and codecs; patch NEW --base OLD --out FILE: a patch "
                                 "that turns the shipped game.vpak OLD into NEW; dlc NEW --base OLD --out FILE: a DLC pack with "
                                 "the entries NEW adds to OLD (ADR-2451)");
    p.positional("action", "keygen, verify, list, patch or dlc", true)
        .positional("pack", "pack file (verify, list; patch, dlc: the new game.vpak)")
        .option("out", "keygen: key file to create (must not exist); patch, dlc: layer pack to write", "")
        .option("base", "patch, dlc: the game.vpak players already have; verify: the game pack a delta patch applies to", "")
        .option("after", "patch: an earlier patch of --base that players already have; the new patch holds only what changed since it and mounts after it (ADR-2516)", "")
        .option("name", "patch, dlc: name shown when the player mounts it (default: the output file name)", "")
        .option("sign-key", "patch, dlc: sign the layer with this key file (a signed game needs signed layers)", "")
        .option("key", "verify: required signer public key (hex)", "")
        .flag("require-signature", "verify: fail on unsigned packs")
        .flag("no-delta", "patch: store changed files whole instead of as deltas against --base");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    const std::string action = p.get("action");
    if (action == "keygen") {
        const fs::Path out = p.get("out");
        if (out.empty()) return error("pack keygen needs --out FILE");
        std::error_code ec;
        if (std::filesystem::exists(out, ec)) return error("refusing to overwrite " + out.string());
        auto key = pack::generate_signing_key();
        if (!key) return error(key.error().message);
        if (auto st = pack::save_signing_key(*key, out); !st) return error(st.error().message);
        std::printf("wrote %s (keep it secret)\npublic key: %s\n", out.string().c_str(), pack::to_hex(key->public_key()).c_str());
        return 0;
    }
    if (action == "patch" || action == "dlc") {
        if (p.get("pack").empty() || p.get("base").empty() || p.get("out").empty())
            return error("pack " + action + " needs the new pack, --base OLD and --out FILE");
        auto base = pack::Pack::open(p.get("base"));
        if (!base) return error(base.error().message);
        auto target = pack::Pack::open(p.get("pack"));
        if (!target) return error(target.error().message);
        if (auto layer = pack::read_layer(**base); !layer || *layer) return error("--base must be a game pack, not a patch or DLC");
        std::shared_ptr<pack::Pack> after;
        if (!p.get("after").empty()) {
            if (action != "patch") return error("--after applies to patches only");
            auto opened = pack::Pack::open(p.get("after"));
            if (!opened) return error(opened.error().message);
            after = std::move(opened).value();
        }
        pack::WriteOptions wo;
        wo.delta = !p.has("no-delta");
        std::optional<pack::SigningKey> key;
        if (!p.get("sign-key").empty()) {
            auto k = pack::load_signing_key(p.get("sign-key"));
            if (!k) return error(k.error().message);
            key = *k;
            wo.signing_key = &*key;
        }
        const fs::Path out = p.get("out");
        const std::string name = p.get("name").empty() ? out.stem().string() : p.get("name");
        auto st = player::write_game_layer(**base, **target, action == "dlc" ? pack::LayerKind::Dlc : pack::LayerKind::Patch, name, out, wo, after.get());
        if (!st) return error(st.error().message);
        std::printf("wrote %s %s: %zu added, %zu changed (%zu as deltas), %zu removed, %zu unchanged; %llu bytes stored%s\n", action.c_str(),
                    out.string().c_str(), st->added, st->changed, st->write.delta_entries, st->removed, st->unchanged,
                    static_cast<unsigned long long>(st->write.stored_bytes), key ? ", signed" : "");
        std::printf("ship it as game/%s/%s%s\n", action == "dlc" ? "dlc" : "patches", out.filename().string().c_str(),
                    after ? " beside the patch it follows" : "");
        return 0;
    }
    if (action != "verify" && action != "list") return error("unknown pack action '" + action + "' (keygen, verify, list, patch, dlc)");
    if (p.get("pack").empty()) return error("pack " + action + " needs a pack file");
    pack::OpenOptions po;
    po.require_signature = p.has("require-signature");
    if (!p.get("key").empty()) {
        auto k = pack::public_key_from_hex(p.get("key"));
        if (!k) return error("--key: " + k.error().message);
        po.trusted_keys.push_back(*k);
    }
    auto pk = pack::Pack::open(p.get("pack"), po);
    if (!pk) return error(pk.error().message);
    const auto& pack = **pk;
    std::uint64_t raw = 0, stored = 0;
    std::size_t compressed = 0;
    for (const auto& e : pack.entries()) {
        raw += e.size;
        stored += e.stored_size;
        if (e.codec != pack::Codec::Stored) ++compressed;
        if (action == "list")
            std::printf("%12llu %12llu %-10s %s\n", static_cast<unsigned long long>(e.size), static_cast<unsigned long long>(e.stored_size),
                        std::string(pack::to_string(e.codec)).c_str(), e.path.c_str());
    }
    if (action == "verify") {
        // A patch's delta entries decode against its game pack (ADR-2507): --base names it.
        if (pack.has_delta_entries()) {
            if (p.get("base").empty()) return error("this patch stores changed files as deltas; verify it with --base game.vpak");
            auto base = pack::Pack::open(p.get("base"));
            if (!base) return error(base.error().message);
            auto info = pack::read_layer(pack);
            if (!info || !*info || (*info)->base != pack::content_id(**base)) return error("--base is not the game pack this patch was made from");
            pk.value()->set_delta_base(std::move(base).value());
        }
        for (const auto& e : pack.entries())
            if (auto bytes = pack.read(e.path); !bytes) return error(e.path + ": " + bytes.error().message);
    }
    std::printf("%s: version %u, %zu entries (%zu zstd), %llu bytes -> %llu stored, %s\n", p.get("pack").c_str(), pack.version(),
                pack.entries().size(), compressed, static_cast<unsigned long long>(raw), static_cast<unsigned long long>(stored),
                pack.signer() ? ("signed by " + pack::to_hex(*pack.signer())).c_str() : "unsigned");
    if (action == "verify") std::printf("ok: every entry digest matches\n");
    return 0;
}

// Collects crash reports, recent session logs, system facts and (with a project) its settings
// and `gamut check` results into one zip for a bug report. Nothing is uploaded; see
// docs/DIAGNOSTICS.md and gamut/player/diagnostics.hpp.
int cmd_diagnose(const std::vector<std::string>& a) {
    cli::Parser p("gamut diagnose", "Bundle crash reports, logs and project checks into a zip for a bug report (nothing is uploaded)");
    p.positional("project", "project folder (optional; adds gamut.project and validation results)")
        .option("out", "zip file to write", "")
        .option("diagnostics", "diagnostics folder to read (default: GAMUT_DIAGNOSTICS_DIR or the user data folder)", "")
        .flag("list", "only list crash reports and logs that would be bundled")
        .flag("no-system", "leave out OS, CPU and memory facts")
        .flag("no-crashes", "leave out crash reports")
        .flag("no-logs", "leave out session logs")
        .flag("no-project", "leave out gamut.project")
        .flag("no-validation", "leave out `gamut check` results")
        .flag("keep-paths", "do not replace home folder, user name and project path");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    const fs::Path dir = p.get("diagnostics").empty() ? crash::default_directory() : fs::Path(p.get("diagnostics"));
    if (p.has("list")) {
        std::printf("diagnostics folder: %s\n", dir.string().c_str());
        const auto reports = crash::list_reports(dir);
        std::printf("crash reports: %zu\n", reports.size());
        for (const auto& r : reports)
            std::printf("  %s  %s  %s\n", r.path.filename().string().c_str(), r.app.c_str(), r.reason.c_str());
        return 0;
    }
    if (p.get("out").empty()) return error("diagnose needs --out FILE.zip (or --list)");
    player::BundleOptions o;
    o.output = p.get("out");
    o.diagnostics_dir = dir;
    o.project = p.get("project");
    o.requested_by = "gamut diagnose";
    o.include_system = !p.has("no-system");
    o.include_crash_reports = !p.has("no-crashes");
    o.include_logs = !p.has("no-logs");
    o.include_project_settings = !p.has("no-project");
    o.include_validation = !p.has("no-validation");
    o.redact_paths = !p.has("keep-paths");
    auto r = player::create_diagnostics_bundle(o);
    if (!r) return error(r.error().message);
    std::printf("wrote %s: %zu files, %zu bytes (%zu crash reports, %zu logs, %zu redactions)\n", r->path.string().c_str(),
                r->files.size(), r->bytes, r->crash_reports, r->logs, r->redactions);
    std::printf("nothing was uploaded; review the bundle before attaching it to a bug report\n");
    return 0;
}

// Native plugins (ADR-0078, docs/PLUGINS.md): list and check `<project>/plugins`, load them for
// real with --load, or scaffold a new C plugin with --new NAME.
int plugins_new(const fs::Path& root, const std::string& name) {
    if (auto st = plugin::scaffold(root / "plugins", name); !st) return error(st.error().message);
    const fs::Path dir = root / "plugins" / name;
    std::printf("created plugin '%s' in %s\n", name.c_str(), dir.string().c_str());
    std::printf("build it: cmake -S %s -B %s && cmake --build %s --config Release\n", dir.string().c_str(),
                (dir / "build").string().c_str(), (dir / "build").string().c_str());
    return 0;
}

int cmd_plugins(const std::vector<std::string>& a) {
    cli::Parser p("gamut plugins", "List, check, load or create native plugins in <project>/plugins");
    p.positional("project", "project folder", true)
        .flag("load", "load and initialize every plugin (as the player does), then shut them down")
        .option("new", "create plugins/NAME with a C template, CMake file and the SDK header", "");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    if (!p.get("new").empty()) return plugins_new(proj->root(), p.get("new"));
    const fs::Path dir = proj->root() / "plugins";
    std::printf("plugin API %u.%u, platform %s\n", GAMUT_PLUGIN_API_MAJOR, GAMUT_PLUGIN_API_MINOR,
                std::string(plugin::platform_key()).c_str());
    int problems = 0;
    if (p.has("load")) {
        plugin::PluginManager pm({.target = "player"});
        pm.load_directory(dir);
        for (const auto& st : pm.statuses()) {
            std::printf("%-24s %-10s %s%s%s\n", st.name.c_str(), plugin::to_string(st.version).c_str(),
                        std::string(plugin::to_string(st.state)).c_str(), st.error.empty() ? "" : ": ", st.error.c_str());
            for (const auto& s : st.systems) std::printf("    system   %s\n", s.c_str());
            for (const auto& f : st.functions) std::printf("    function %s\n", f.c_str());
            if (st.state == plugin::State::Failed || st.state == plugin::State::Rejected || st.state == plugin::State::Skipped)
                ++problems;
        }
        std::printf("%zu loaded, %d problems\n", pm.loaded_count(), problems);
        return problems ? 1 : 0;
    }
    std::vector<plugin::DiscoveryIssue> issues;
    const auto manifests = plugin::discover(dir, &issues);
    for (const auto& i : issues) {
        std::printf("error: %s: %s\n", i.path.string().c_str(), i.message.c_str());
        ++problems;
    }
    const auto resolved = plugin::resolve(manifests);
    for (const auto& m : manifests) {
        std::string state = m.enabled ? "ready" : "disabled";
        if (auto it = resolved.rejected.find(m.name); it != resolved.rejected.end()) {
            state = "error: " + it->second;
            ++problems;
        } else if (m.enabled) {
            const auto lib = m.libraries.find(std::string(plugin::platform_key()));
            if (lib == m.libraries.end()) state = "warning: no library for this platform";
            else if (std::error_code ec; !std::filesystem::is_regular_file(m.dir / lib->second, ec))
                state = "warning: " + lib->second + " is not built";
        }
        std::printf("%-24s %-10s %s\n", m.name.c_str(), plugin::to_string(m.version).c_str(), state.c_str());
    }
    std::printf("%zu plugins, %d problems\n", manifests.size(), problems);
    return problems ? 1 : 0;
}

// World partition (6h, ADR-0090): moves the scene's streamable root subtrees into grid cell
// scenes under DIR, writes DIR.vworld and rewrites the scene as the persistent part.
// ---- gamut library: the Studio Asset Store from a terminal (ADR-0174) ----------------------

library::Provider* find_provider(std::vector<std::unique_ptr<library::Provider>>& all, std::string_view id) {
    for (auto& p : all)
        if (p->info().id == id) return p.get();
    return nullptr;
}

struct LibrarySession {
    std::unique_ptr<library::HttpClient> curl = library::make_curl_client();
    library::CachingHttpClient http{*curl, fs::user_data_dir() / "store_cache" / "http", std::chrono::hours(12)};
    std::vector<std::unique_ptr<library::Provider>> providers = library::make_all_providers();
    LibrarySession() {
        if (const char* token = std::getenv("GAMUT_SKETCHFAB_TOKEN"))
            if (auto* p = find_provider(providers, "sketchfab")) p->set_api_key(token);
    }
};

int cmd_library(const std::vector<std::string>& a) {
    constexpr const char* kLibraryUsage =
        "usage: gamut library <subcommand>\n"
        "  providers                                         list content providers and their licences\n"
        "  search <provider> [words] [--type T] [--page N]   search a provider (T: model, material, hdri, texture, audio, pack)\n"
        "  install <project> <provider> <id> [--variant V] [--query Q] [--replace]\n"
        "                                                    download into assets/library/<provider>/<id> and import\n"
        "  import-zip <project> <provider> <id> <zip> [--query Q]  import a pack downloaded from the provider's site (Kenney)\n"
        "  list <project>                                    installed assets with licences\n"
        "  remove <project> <folder>                         uninstall (folder as printed by list)\n"
        "  credits <project>                                 regenerate CREDITS.md\n"
        "Sketchfab downloads read your API token from GAMUT_SKETCHFAB_TOKEN.\n";
    if (a.empty() || wants_help(a)) return std::printf("%s", kLibraryUsage), a.empty() ? 1 : 0;
    const std::string& sub = a[0];
    const std::vector<std::string> args(a.begin() + 1, a.end());
    LibrarySession session;
    if (sub == "providers") {
        for (const auto& p : session.providers) {
            const auto& i = p->info();
            std::string types;
            for (auto t : i.types) types += std::string(types.empty() ? "" : ", ") + library::to_string(t);
            std::printf("%-13s %s (%s)\n              %s\n              types: %s%s%s\n", i.id.c_str(), i.name.c_str(), i.homepage.c_str(),
                        i.description.c_str(), types.c_str(), i.needs_api_key ? "; needs your account token" : "",
                        i.browse_only ? "; download on the provider's site, then import-zip" : "");
        }
        return 0;
    }
    const auto open_db = [](const std::string& path) -> Result<std::unique_ptr<assets::AssetDatabase>> {
        auto proj = project::Project::open(path);
        if (!proj) return proj.error();
        return assets::AssetDatabase::open(proj->root());
    };
    // Finds `id` among the provider's results for `query` (default: the id itself).
    const auto lookup = [&](library::Provider& p, const std::string& id, std::string query) -> Result<library::LibraryAsset> {
        if (query.empty()) query = id;
        for (std::uint32_t page = 0; page < 5; ++page) {
            library::SearchQuery q;
            q.text = query;
            q.page = page;
            q.page_size = 48;
            auto r = p.search(session.http, q);
            if (!r) return r.error();
            for (auto& asset : r->assets)
                if (asset.id == id) return std::move(asset);
            if (!r->has_more) break;
        }
        return make_error(ErrorCode::NotFound, std::format("'{}' not found on {} (try --query with words from its name)", id, p.info().name));
    };
    if (sub == "search") {
        std::vector<std::string> positionals;
        std::map<std::string, std::string> opts;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (args[i].starts_with("--")) {
                if (i + 1 >= args.size()) return error(args[i] + " needs a value");
                opts[args[i].substr(2)] = args[i + 1];
                ++i;
            } else {
                positionals.push_back(args[i]);
            }
        }
        for (const auto& [k, v] : opts)
            if (k != "type" && k != "page") return error("unknown option --" + k);
        if (positionals.empty()) return error("search needs a provider id (see `gamut library providers`)");
        auto* prov = find_provider(session.providers, positionals[0]);
        if (!prov) return error("unknown provider '" + positionals[0] + "' (see `gamut library providers`)");
        std::string words;
        for (std::size_t i = 1; i < positionals.size(); ++i) words += (words.empty() ? "" : " ") + positionals[i];
        library::SearchQuery q;
        q.text = words;
        q.page = opts.contains("page") ? static_cast<std::uint32_t>(std::strtoul(opts["page"].c_str(), nullptr, 10)) : 0u;
        if (opts.contains("type")) q.type = static_cast<int>(library::asset_type_from_string(opts["type"]));
        auto r = prov->search(session.http, q);
        if (!r) return error(r.error().message);
        for (const auto& asset : r->assets)
            std::printf("%-40s %-9s %-36s %s\n", asset.id.c_str(), library::to_string(asset.type), asset.name.substr(0, 36).c_str(),
                        asset.licence.id.c_str());
        std::printf("%zu shown%s. %s\n", r->assets.size(), r->has_more ? ", more with --page" : "", prov->info().credit.c_str());
        return 0;
    }
    if (sub == "install" || sub == "import-zip") {
        const bool zip = sub == "import-zip";
        cli::Parser p("gamut library " + sub, zip ? "Import a downloaded pack" : "Install an asset into a project");
        p.positional("project", "project folder", true).positional("provider", "provider id", true).positional("id", "asset id", true);
        if (zip) p.positional("zip", "downloaded .zip", true);
        p.option("variant", "variant id (resolution / format)", "").option("query", "search words that find the asset", "").flag("replace", "reinstall");
        if (auto st = p.parse(args); !st) return error(st.error().message);
        auto* prov = find_provider(session.providers, p.get("provider"));
        if (!prov) return error("unknown provider '" + p.get("provider") + "'");
        auto asset = lookup(*prov, p.get("id"), p.get("query"));
        if (!asset) return error(asset.error().message);
        auto db = open_db(p.get("project"));
        if (!db) return error(db.error().message);
        library::InstallOptions o;
        o.variant = p.get("variant");
        o.replace = p.has("replace");
        o.progress = [last = std::string()](const library::InstallProgress& pr) mutable {
            if (pr.stage != last) std::printf("  %3d%%  %s\n", static_cast<int>(pr.fraction * 100.0f), pr.stage.c_str()), last = pr.stage;
        };
        std::printf("%s - %s\n  licence: %s\n", asset->name.c_str(), asset->page_url.c_str(), asset->licence.name.c_str());
        auto r = zip ? library::import_archive(*asset, p.get("zip"), **db, o) : library::install(*prov, session.http, *asset, **db, o);
        if (!r) return error(r.error().message);
        if (r->already_installed) std::printf("already installed: assets/%s (use --replace to reinstall)\n", r->folder.c_str());
        jobs::JobSystem jobs;
        const auto ir = (*db)->import_all(&jobs);
        for (const auto& m : ir.messages) std::printf("  %s\n", m.c_str());
        std::printf("  100%%  Imported\ninstalled assets/%s (%zu files), primary: %s\n%s\n", r->folder.c_str(), r->files.size(), r->primary.c_str(),
                    asset->attribution().c_str());
        return ir.failed ? 1 : 0;
    }
    if (sub == "list" || sub == "credits") {
        cli::Parser p("gamut library " + sub, "");
        p.positional("project", "project folder", true);
        if (auto st = p.parse(args); !st) return error(st.error().message);
        auto proj = project::Project::open(p.get("project"));
        if (!proj) return error(proj.error().message);
        if (sub == "credits") {
            if (auto st = library::write_credits(proj->root()); !st) return error(st.error().message);
            std::printf("wrote %s\n", (proj->root() / "CREDITS.md").string().c_str());
            return 0;
        }
        std::vector<std::string> errors;
        for (const auto& ia : library::installed_assets(proj->root(), &errors))
            std::printf("%-48s %-30s %s%s\n", ia.folder.c_str(), ia.asset.name.substr(0, 30).c_str(), ia.asset.licence.id.c_str(),
                        ia.asset.licence.attribution_required ? " (attribution required)" : "");
        for (const auto& e : errors) std::printf("unreadable record: %s\n", e.c_str());
        return errors.empty() ? 0 : 1;
    }
    if (sub == "remove") {
        cli::Parser p("gamut library remove", "");
        p.positional("project", "project folder", true).positional("folder", "installed folder", true);
        if (auto st = p.parse(args); !st) return error(st.error().message);
        auto db = open_db(p.get("project"));
        if (!db) return error(db.error().message);
        if (auto st = library::uninstall(**db, p.get("folder")); !st) return error(st.error().message);
        std::printf("removed assets/%s\n", p.get("folder").c_str());
        return 0;
    }
    return error("unknown library subcommand '" + sub + "'\n" + kLibraryUsage);
}

int cmd_pathtrace(const std::vector<std::string>& a) {
    cli::Parser p("gamut pathtrace", "Render a reference image of a scene with the path tracer (ADR-2420, ADR-2423)");
    p.positional("project", "project folder", true)
        .option("scene", "scene to render (project-relative; default: the startup scene)", "")
        .option("out", "image to write: .png (tonemapped, sRGB) or .hdr (linear radiance)", "pathtrace.png")
        .option("width", "image width in pixels", "640")
        .option("height", "image height in pixels", "360")
        .option("samples", "samples per pixel (more = less noise, slower)", "64")
        .option("bounces", "indirect bounces", "4")
        .option("seed", "random seed", "0")
        .option("threads", "worker threads (0 = all cores)", "0")
        .option("exposure", "extra exposure in stops for the .png, on top of the Environment's", "0")
        .option("tonemap", "aces|none, for the .png", "aces")
        .option("camera", "x,y,z: camera position (default: the scene's primary camera)", "")
        .option("target", "x,y,z: the point the camera looks at (with --camera)", "0,0,0")
        .option("fov", "vertical field of view in degrees (with --camera)", "60")
        .flag("gpu", "trace on the GPU (compute) instead of the CPU; same image, usually much faster")
        .flag("denoise", "smooth the result with the edge-aware denoiser (biased; for previews and low sample counts)");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    auto vec3 = [](const std::string& text, math::Vec3& out) {
        float v[3];
        int n = 0;
        std::size_t at = 0;
        while (n < 3) {
            const std::size_t comma = text.find(',', at);
            const std::string part = text.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
            char* end = nullptr;
            v[n] = std::strtof(part.c_str(), &end);
            if (part.empty() || end == part.c_str() || *end != '\0' || !std::isfinite(v[n])) return false;
            ++n;
            if (comma == std::string::npos) break;
            at = comma + 1;
        }
        if (n != 3 || text.find(',', at) != std::string::npos) return false;
        out = {v[0], v[1], v[2]};
        return true;
    };
    player::PathTraceProjectOptions o;
    render::PathTraceSettings& ps = o.settings;
    std::uint32_t threads = 0;
    float exposure = 0, fov = 60;
    try {
        ps.width = static_cast<std::uint32_t>(std::clamp(std::stoi(p.get("width")), 1, 16384));
        ps.height = static_cast<std::uint32_t>(std::clamp(std::stoi(p.get("height")), 1, 16384));
        ps.samples = static_cast<std::uint32_t>(std::clamp(std::stoi(p.get("samples")), 1, 1 << 20));
        ps.bounces = static_cast<std::uint32_t>(std::clamp(std::stoi(p.get("bounces")), 0, 64));
        ps.seed = std::stoull(p.get("seed"));
        threads = static_cast<std::uint32_t>(std::clamp(std::stoi(p.get("threads")), 0, 256));
        exposure = std::stof(p.get("exposure"));
        fov = std::stof(p.get("fov"));
    } catch (const std::exception&) {
        return error("--width, --height, --samples, --bounces, --seed, --threads, --exposure and --fov must be numbers");
    }
    if (!std::isfinite(exposure) || !std::isfinite(fov) || fov < 1.0f || fov > 170.0f)
        return error("--exposure must be finite and --fov between 1 and 170 degrees");
    const std::string tonemap = p.get("tonemap");
    if (tonemap != "aces" && tonemap != "none") return error("--tonemap must be aces or none");
    if (const std::string cam = p.get("camera"); !cam.empty()) {
        if (!vec3(cam, ps.camera.position)) return error("--camera must be three numbers x,y,z");
        if (!vec3(p.get("target"), ps.camera.target)) return error("--target must be three numbers x,y,z");
        if (math::length(ps.camera.target - ps.camera.position) < 1e-6f) return error("--target must differ from --camera");
        ps.camera.fov_y = math::radians(fov);
        o.scene_camera = false;
    }
    const std::string out = p.get("out");
    const std::string ext = std::filesystem::path(out).extension().string();
    if (ext != ".png" && ext != ".hdr") return error("--out must end in .png or .hdr");
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    project::register_components();
    o.scene = p.get("scene");
    o.denoise = p.has("denoise");
    jobs::JobSystem workers(threads);
    o.jobs = &workers;
    std::unique_ptr<platform::Platform> plat;
    std::unique_ptr<rhi::Device> device;
    if (p.has("gpu")) {
#if !defined(_WIN32) && !defined(__APPLE__)
        // A headless Linux box (CI, SSH) has no display; SDL's offscreen driver still opens a GPU.
        if (!std::getenv("SDL_VIDEO_DRIVER") && !std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY"))
            setenv("SDL_VIDEO_DRIVER", "offscreen", 1);
#endif
        platform::PlatformDesc pd;
        pd.gamepad = false;
        auto pr = platform::Platform::create(pd);
        if (!pr) return error("--gpu: " + pr.error().message);
        plat = std::move(pr).value();
        rhi::DeviceDesc dd;
        dd.headless = true;
        auto dr = rhi::Device::create(dd);
        if (!dr) return error("--gpu: no GPU device: " + dr.error().message);
        device = std::move(dr).value();
        o.device = device.get();
    }
    auto r = player::path_trace_project(*proj, o);
    if (!r) return error(r.error().message);
    for (const auto& w : r->warnings) std::fprintf(stderr, "gamut: warning: %s\n", w.c_str());
    if (o.scene_camera && !r->used_scene_camera)
        std::fprintf(stderr, "gamut: warning: the scene has no perspective camera; rendering from the default view (use --camera)\n");
    if (ext == ".hdr") {
        auto bytes = render::encode_hdr(r->image);
        if (!bytes) return error(bytes.error().message);
        if (auto wr = fs::write_atomic(out, *bytes); !wr) return error(wr.error().message);
    } else if (auto wr = render::save_png(out, render::path_trace_display(r->image, exposure + std::log2(r->exposure), tonemap == "aces")); !wr) {
        return error(wr.error().message);
    }
    std::printf("traced %u meshes (%llu triangles) and %u lights at %ux%u, %u samples, %u bounces on the %s in %.1f s; wrote %s\n",
                r->meshes, static_cast<unsigned long long>(r->stats.triangles), r->lights, ps.width, ps.height, ps.samples, ps.bounces,
                r->gpu ? (r->denoised ? "GPU, denoised" : "GPU") : (r->denoised ? "CPU, denoised" : "CPU"), r->seconds, out.c_str());
    return 0;
}

int cmd_bake_lighting(const std::vector<std::string>& a) {
    cli::Parser p("gamut bake-lighting", "Bake static lighting (lightmaps) for a scene's Lightmapped mesh renderers");
    p.positional("project", "project folder", true)
        .option("scene", "scene to bake (project-relative; default: the startup scene)", "")
        .option("out", "project-relative .vlightmap to write (default: the Environment's lightmap, else next to the scene)", "")
        .option("samples", "rays per texel (more = less noise, slower)", "128")
        .option("bounces", "indirect bounces", "3")
        .option("density", "lightmap texels per metre", "8")
        .option("max-size", "largest atlas side in texels (density is lowered to fit)", "2048")
        .option("threads", "worker threads (0 = all cores)", "0")
        .flag("direct", "also bake direct light from the scene's lights (otherwise only sky and bounce light)")
        .option("probe-spacing", "metres between baked light probes for dynamic objects", "2")
        .option("probe-bounds", "x0,y0,z0,x1,y1,z1: the box the baked light probes cover (default: the whole scene, padded); "
                                "a smaller box packs the capped probe grid closer, so less light leaks through walls", "")
        .flag("no-probes", "do not bake light probes (dynamic objects keep sky ambient)")
        .flag("mark-static", "first mark every mesh that cannot move (no dynamic/kinematic body, character, animator or script) as Static Lighting")
        .flag("dry-run", "bake and report without writing files");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    project::register_components();
    player::BakeLightingOptions o;
    render::LightmapSettings& ls = o.settings;
    std::uint32_t threads = 0;
    try {
        ls.samples = static_cast<std::uint32_t>(std::clamp(std::stoi(p.get("samples")), 1, 65536));
        ls.bounces = static_cast<std::uint32_t>(std::clamp(std::stoi(p.get("bounces")), 0, 16));
        ls.texels_per_unit = std::stof(p.get("density"));
        ls.max_atlas_size = static_cast<std::uint32_t>(std::clamp(std::stoi(p.get("max-size")), 64, 8192));
        threads = static_cast<std::uint32_t>(std::clamp(std::stoi(p.get("threads")), 0, 256));
        ls.probe_spacing = std::stof(p.get("probe-spacing"));
    } catch (const std::exception&) {
        return error("--samples, --bounces, --density, --max-size, --threads and --probe-spacing must be numbers");
    }
    if (!(ls.probe_spacing >= 0.25f) || !std::isfinite(ls.probe_spacing)) return error("--probe-spacing must be at least 0.25");
    if (const std::string pb = p.get("probe-bounds"); !pb.empty()) {
        float v[6];
        int n = 0;
        std::size_t at = 0;
        bool whole = false; // the sixth number ended the string
        while (n < 6 && at <= pb.size()) {
            const std::size_t comma = pb.find(',', at);
            const std::string part = pb.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
            char* end = nullptr;
            v[n] = std::strtof(part.c_str(), &end);
            if (part.empty() || end == part.c_str() || *end != '\0' || !std::isfinite(v[n])) break;
            ++n;
            if (comma == std::string::npos) {
                whole = true;
                break;
            }
            at = comma + 1;
        }
        if (n != 6 || !whole || !(v[3] > v[0] && v[4] > v[1] && v[5] > v[2]))
            return error("--probe-bounds must be six numbers x0,y0,z0,x1,y1,z1 with x1 > x0, y1 > y0 and z1 > z0");
        ls.probe_bounds = {math::Vec3{v[0], v[1], v[2]}, math::Vec3{v[3], v[4], v[5]}};
    }
    ls.probes = !p.has("no-probes");
    if (!(ls.texels_per_unit > 0.0f) || !std::isfinite(ls.texels_per_unit)) return error("--density must be positive");
    ls.include_direct = p.has("direct");
    o.scene = p.get("scene");
    o.out = p.get("out");
    o.mark_static = p.has("mark-static");
    o.dry_run = p.has("dry-run");
    jobs::JobSystem workers(threads);
    o.jobs = &workers;
    auto r = player::bake_project_lighting(*proj, o);
    if (!r) return error(r.error().message);
    if (o.mark_static) std::printf("marked %u mesh renderers as Static Lighting\n", r->marked);
    const auto& bake = r->bake;
    for (const auto& w : bake.warnings) std::fprintf(stderr, "gamut: warning: %s\n", w.c_str());
    const auto& st = bake.stats;
    std::printf("baked %u lightmapped renderers (%u blockers, %u lights): %ux%u atlas at %.2f texels/m, %llu texels "
                "(%llu inside geometry), %llu rays in %.1f s\n",
                bake.receivers, bake.blockers, bake.lights, st.width, st.height, st.texels_per_unit,
                static_cast<unsigned long long>(st.texels), static_cast<unsigned long long>(st.invalid_texels),
                static_cast<unsigned long long>(st.rays), r->seconds);
    if (st.probes > 0) {
        const auto& pr = bake.file.probes;
        std::printf("baked %u light probes (%ux%ux%u, %u moved out of geometry, %u inside geometry, %u dilated) in %.1f s\n",
                    st.probes, pr.counts[0], pr.counts[1], pr.counts[2], st.offset_probes, st.invalid_probes, st.dilated_probes,
                    st.probe_ms / 1000.0);
    }
    if (o.dry_run) return std::printf("dry run: would write %s\n", r->out.c_str()), 0;
    if (r->added_environment) std::printf("added an Environment entity (default sky) to reference the lightmap\n");
    std::printf("wrote %s%s\n", r->out.c_str(), r->scene_updated ? std::format(" and updated {}", r->scene).c_str() : "");
    return 0;
}

int cmd_world(const std::vector<std::string>& a) {
    cli::Parser p("gamut world", "Split a scene into streamed world cells");
    p.positional("project", "project folder", true)
        .option("scene", "scene to partition (project-relative; default: the startup scene)", "")
        .option("out", "project-relative folder for the cell scenes; the descriptor is <out>.vworld", "")
        .option("cell-size", "grid cell size in world units (XZ)", "64")
        .option("load-radius", "distance at which cells load (0 = 1.5 x cell size)", "0")
        .option("name", "world name", "World")
        .flag("dry-run", "print the partition without writing files");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    if (p.get("out").empty()) return error("--out DIR is required");
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    const std::string rel = p.get("scene").empty() ? proj->settings().startup_scene : p.get("scene");
    auto path = proj->resolve(rel);
    if (!path) return error(path.error().message);
    scene::Scene s;
    if (auto st = s.load_file(*path); !st) return error(st.error().message);
    world::PartitionSettings ps;
    try {
        ps.cell_size = std::stof(p.get("cell-size"));
        ps.load_radius = std::stof(p.get("load-radius"));
    } catch (const std::exception&) {
        return error("--cell-size and --load-radius must be numbers");
    }
    ps.directory = p.get("out");
    ps.name = p.get("name");
    const std::string world_rel = ps.directory + std::string(world::kWorldExtension);
    auto part = world::partition_scene(s, ps, world_rel);
    if (!part) return error(part.error().message);
    for (std::size_t i = 0; i < part->world.cells.size(); ++i) // cells and their documents share one order
        std::printf("  %-16s %-48s %zu entities\n", part->world.cells[i].name.c_str(), part->world.cells[i].scene.c_str(),
                    part->cells[i].second["entities"].size());
    std::printf("%zu cells, %zu entities moved out of %s\n", part->world.cells.size(), part->moved_entities, rel.c_str());
    if (p.has("dry-run")) return 0;
    for (const auto& [cell_rel, doc] : part->cells) {
        const fs::Path out = proj->root() / cell_rel;
        std::error_code ec;
        std::filesystem::create_directories(out.parent_path(), ec);
        if (auto st = fs::write_text_atomic(out, json::stringify(doc)); !st) return error(st.error().message);
    }
    if (auto st = world::save_world_file(part->world, proj->root() / world_rel); !st) return error(st.error().message);
    if (auto st = fs::write_text_atomic(*path, json::stringify(part->persistent)); !st) return error(st.error().message);
    std::printf("wrote %s and rewrote %s as the persistent scene\n", world_rel.c_str(), rel.c_str());
    return 0;
}

// gamut hlod (ADR-2452): every cell's static meshes merged per colour and simplified into a proxy
// the streamer shows while the cell is not loaded.
int cmd_hlod(const std::vector<std::string>& a) {
    cli::Parser p("gamut hlod", "Build HLOD proxies for a streamed world: each cell's static meshes merged and simplified");
    p.positional("project", "project folder", true)
        .positional("world", "project-relative .vworld descriptor", true)
        .option("max-error", "simplification error, relative to a cell's extent", "0.02")
        .option("min-size", "leave out objects smaller than this (bounds diagonal, metres)", "0.5")
        .option("max-triangles", "simplify further while a cell's proxy has more triangles", "20000")
        .option("radius", "set the world's HLOD radius (0 = keep; default 4 x load radius)", "0")
        .flag("shadows", "let proxies cast shadows");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message);
    runtime::HlodSettings hs;
    float radius = 0.0f;
    try {
        hs.max_error = std::stof(p.get("max-error"));
        hs.min_size = std::stof(p.get("min-size"));
        hs.max_triangles = static_cast<std::uint32_t>(std::stoul(p.get("max-triangles")));
        radius = std::stof(p.get("radius"));
    } catch (const std::exception&) {
        return error("--max-error, --min-size, --max-triangles and --radius must be numbers");
    }
    if (!(radius >= 0.0f) || !std::isfinite(radius)) return error("--radius must be zero or positive");
    hs.cast_shadows = p.has("shadows");
    hs.prepare = [](scene::Scene& cell) { // procedural content exists only once built
        if (cell.world().count<procgen::CityComponent>() > 0) (void)procgen::build_city(cell);
        (void)procgen::build_trees(cell);
    };
    auto db = assets::AssetDatabase::open(proj->root());
    if (!db) return error(db.error().message);
    const std::string world_rel = p.get("world");
    auto rep = runtime::build_world_hlod(**db, world_rel, hs);
    if (!rep) return error(rep.error().message);
    std::uint64_t in = 0, out = 0;
    for (const runtime::CellHlodReport& c : rep->cells) {
        in += c.triangles_in;
        out += c.triangles_out;
        if (c.scene.empty()) std::printf("  %-16s no static geometry, no proxy\n", c.cell.c_str());
        else
            std::printf("  %-16s %u objects (%u left out) -> %u meshes, %u -> %u triangles\n", c.cell.c_str(), c.objects, c.skipped,
                        c.meshes, c.triangles_in, c.triangles_out);
        for (const std::string& w : c.warnings) std::printf("    %s\n", w.c_str());
    }
    if (radius > 0.0f) {
        auto wpath = proj->resolve(world_rel);
        if (!wpath) return error(wpath.error().message);
        auto desc = world::load_world_file(*wpath);
        if (!desc) return error(desc.error().message);
        desc->hlod_radius = radius;
        if (auto st = world::save_world_file(*desc, *wpath); !st) return error(st.error().message);
    }
    std::printf("%u of %zu cells have proxies, %llu -> %llu triangles; updated %s\n", rep->proxies, rep->cells.size(),
                static_cast<unsigned long long>(in), static_cast<unsigned long long>(out), world_rel.c_str());
    return 0;
}

// Hidden: crashes on purpose so tests can check the crash handlers end to end.
int cmd_crash_test(const std::vector<std::string>& a) {
    if (a.empty() || !crash::trigger(a[0])) return error("crash-test needs segv, abort, terminate or assert");
    return 0;
}

// ---- gamut debug-adapter (ADR-0099) ------------------------------------------------------------

// Messages from the debugger client, read by a background thread from stdin.
class DapInbox {
public:
    void push(json::Value v) {
        {
            std::lock_guard lock(mutex_);
            queue_.push_back(std::move(v));
        }
        cv_.notify_one();
    }
    void close() {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        cv_.notify_one();
    }
    // Blocks until a message arrives (nullopt: stdin closed).
    std::optional<json::Value> wait() {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] { return closed_ || !queue_.empty(); });
        return take();
    }
    std::optional<json::Value> poll() {
        std::lock_guard lock(mutex_);
        return take();
    }
    bool closed() {
        std::lock_guard lock(mutex_);
        return closed_ && queue_.empty();
    }

private:
    std::optional<json::Value> take() {
        if (queue_.empty()) return std::nullopt;
        json::Value v = std::move(queue_.front());
        queue_.pop_front();
        return v;
    }
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<json::Value> queue_;
    bool closed_{false};
};

// Collects script logs and warnings for the client's debug console (flushed on the main thread).
class DapLogSink final : public log::Sink {
public:
    void write(const log::Record& r) override {
        if (r.category != "script" && r.level < log::Level::Warn) return;
        std::lock_guard lock(mutex_);
        pending_.emplace_back(r.level >= log::Level::Warn ? "stderr" : "stdout", r.message + "\n");
    }
    void flush_to(script::DapSession& dap) {
        std::vector<std::pair<std::string, std::string>> out;
        {
            std::lock_guard lock(mutex_);
            out.swap(pending_);
        }
        for (const auto& [category, text] : out) dap.output(category, text);
    }

private:
    std::mutex mutex_;
    std::vector<std::pair<std::string, std::string>> pending_;
};

int cmd_debug_adapter(const std::vector<std::string>& a) {
    cli::Parser p("gamut debug-adapter",
                  "Debug Adapter Protocol server on stdin/stdout: breakpoints, stepping and inspection of a "
                  "project's Luau scripts in a headless game. Started by editors such as VS Code (tools/vscode-gamut); "
                  "the `launch` request takes {project, scene?, frames?, stopOnEntry?, saves?, noDebug?}.");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message);

    // The protocol owns the real stdout; anything else printing to stdout goes to stderr.
    std::fflush(stdout);
#ifdef _WIN32
    const int out_fd = _dup(1);
    _dup2(2, 1);
    _setmode(out_fd, _O_BINARY);
    _setmode(0, _O_BINARY);
#else
    const int out_fd = dup(1);
    dup2(2, 1);
#endif
    if (out_fd < 0) return error("cannot duplicate stdout");
    std::mutex out_mutex;
    auto send = [&](const json::Value& m) {
        const std::string bytes = script::dap_encode(m);
        std::lock_guard lock(out_mutex);
        std::size_t done = 0;
        while (done < bytes.size()) {
#ifdef _WIN32
            const int n = _write(out_fd, bytes.data() + done, static_cast<unsigned>(bytes.size() - done));
#else
            const auto n = ::write(out_fd, bytes.data() + done, bytes.size() - done);
#endif
            if (n <= 0) return;
            done += static_cast<std::size_t>(n);
        }
    };

    DapInbox inbox;
    std::thread([&inbox] {
        script::DapDecoder decoder;
        char buf[4096];
        for (;;) {
#ifdef _WIN32
            const int n = _read(0, buf, sizeof buf);
#else
            const auto n = ::read(0, buf, sizeof buf);
#endif
            if (n <= 0) break;
            decoder.feed(std::string_view(buf, static_cast<std::size_t>(n)));
            for (;;) {
                auto m = decoder.next();
                if (!m || !*m) {
                    if (!m) std::fprintf(stderr, "gamut debug-adapter: %s\n", m.error().message.c_str());
                    break;
                }
                inbox.push(std::move(**m));
            }
        }
        inbox.close();
    }).detach(); // blocked in read() until the client closes stdin; the process may exit first

    script::DapSession dap(send, [&inbox] { return inbox.wait(); });
    auto sink = std::make_shared<DapLogSink>();
    log::logger().add_sink(sink);
    std::unique_ptr<Headless> game;
    std::uint64_t frames = 0;
    bool running = false;

    auto handle = [&](const json::Value& m) {
        if (dap.handle(m)) return;
        const std::string command = m["command"].as_string_or("");
        if (command != "launch") {
            dap.respond(m, false, json::Value::object(), "unsupported request: " + command);
            return;
        }
        if (game) {
            dap.respond(m, false, json::Value::object(), "already launched");
            return;
        }
        const json::Value& args = m["arguments"];
        const std::string project = args["project"].as_string_or("");
        if (project.empty()) {
            dap.respond(m, false, json::Value::object(), "launch needs \"project\": the project folder");
            return;
        }
        const bool no_debug = args["noDebug"].as_bool(false);
        auto hs = std::make_unique<Headless>();
        if (auto st = hs->open(project, args["scene"].as_string_or(""), args["saves"].as_string_or(""),
                               player::kFixedRunSeed, !no_debug);
            !st) {
            dap.respond(m, false, json::Value::object(), st.error().message);
            return;
        }
        game = std::move(hs);
        frames = static_cast<std::uint64_t>(std::max<std::int64_t>(0, args["frames"].as_int(0)));
        if (!no_debug) dap.attach(*game->host, game->proj->root() / "assets");
        if (args["stopOnEntry"].as_bool(false)) game->host->request_pause();
        dap.respond(m, true);
        dap.event("initialized");
    };

    std::uint64_t f = 0;
    std::optional<Pacer> pacer;
    while (!dap.disconnected()) {
        if (!running) {
            auto m = inbox.wait();
            if (!m) break;
            handle(*m);
            running = game && dap.configured();
            if (running) pacer.emplace(60.0);
            continue;
        }
        while (auto m = inbox.poll()) handle(*m);
        if (dap.disconnected() || inbox.closed()) break;
        game->sim.tick(game->scene, 1.0f / 60.0f);
        game->input.end_frame();
        sink->flush_to(dap);
        dap.poll();
        if (frames && ++f >= frames) {
            json::Value body = json::Value::object();
            body.set("exitCode", 0);
            dap.event("exited", std::move(body));
            break;
        }
        pacer->wait();
    }
    sink->flush_to(dap);
    dap.detach();
    log::logger().remove_sink(sink);
    dap.event("terminated");
    game.reset();
    std::fflush(stderr);
    // The stdin reader thread may still be blocked: leave without running its destructors.
    std::_Exit(0);
}


// `gamut merge` (ADR-0578): three-way merge of Gamut JSON documents, usable as a git merge
// driver. Exit 0 when clean, 1 with conflicts (merged file written, ours kept at each conflict
// unless --prefer theirs), 2 when the inputs cannot be merged structurally.
// `gamut ci` (ADR-0604): a ready-made workflow that checks, simulates, replays and exports the game.
int cmd_ci(const std::vector<std::string>& a) {
    cli::Parser p("gamut ci", "Write a CI workflow that builds Gamut and checks, simulates, replays and exports this game");
    p.positional("project", "project folder", true)
        .option("provider", "github (.github/workflows/gamut.yml) or gitlab (.gitlab-ci.yml)", "github")
        .option("engine-repo", "Gamut repository to build the tool from", "https://github.com/FenXtD/gamut.git")
        .option("engine-ref", "Gamut commit, tag or branch (pin a commit so builds repeat)", "main")
        .option("frames", "headless gameplay frames for `gamut simulate` (0 skips it)", "600")
        .option("artifact", "export folder and artifact name (default: from the project name)")
        .flag("no-export", "check and simulate only")
        .flag("force", "replace an existing workflow file")
        .flag("print", "print the workflow instead of writing it");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    auto provider = project::parse_ci_provider(p.get("provider"));
    if (!provider) return error(provider.error().message);
    project::CiOptions o;
    o.provider = *provider;
    o.engine_repo = p.get("engine-repo");
    o.engine_ref = p.get("engine-ref");
    o.simulate_frames = static_cast<int>(p.get_number("frames", 600));
    o.export_game = !p.has("no-export");
    if (p.has("artifact")) o.artifact = p.get("artifact");
    else if (auto proj = project::Project::open(p.get("project"))) o.artifact = project::ci_artifact_name(proj->settings().name);
    if (p.has("print")) {
        auto t = project::ci_recipe_text(o);
        if (!t) return error(t.error().message);
        return std::printf("%s", t->c_str()), 0;
    }
    auto w = project::write_ci_recipe(p.get("project"), o, p.has("force"));
    if (!w) return error(w.error().message);
    if (!w->written) return error(w->file.string() + " already exists (--force replaces it)");
    std::printf("wrote %s\nproject folder in the repository: %s\nengine: %s at %s\n", w->file.string().c_str(), w->project_dir.c_str(),
                o.engine_repo.c_str(), o.engine_ref.c_str());
    if (!w->in_git) std::printf("note: not inside a git repository; the workflow assumes the project is the repository root\n");
    return 0;
}

// Find in files (ADR-1144): grep-style results (path:line:column: text; the column counts
// characters, ADR-1531, and --json also gives the byte column), exit 0 when something
// matched, 1 when nothing did, 2 on errors.
// Asset size audit (ADR-1145): what each asset adds to an export and which assets nothing uses.
int cmd_size(const std::vector<std::string>& a) {
    cli::Parser p("gamut size", "Show what every asset adds to an exported game (largest first) and which assets nothing uses");
    p.positional("project", "project folder or gamut.project", true)
        .option("top", "how many assets to list", "20")
        .flag("unused", "list only assets no scene or project file reaches")
        .flag("import", "import assets that need it first, so textures and models show their cooked size")
        .flag("json", "print every asset as JSON");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help()), 2;
    std::size_t top = 0;
    const std::string top_text = p.get("top");
    if (const auto res = std::from_chars(top_text.data(), top_text.data() + top_text.size(), top);
        res.ec != std::errc{} || res.ptr != top_text.data() + top_text.size() || top == 0)
        return error("--top must be a positive number"), 2;
    auto proj = project::Project::open(p.get("project"));
    if (!proj) return error(proj.error().message), 2;
    auto db = assets::AssetDatabase::open(proj->root());
    if (!db) return error(db.error().message), 2;
    if (p.has("import")) {
        jobs::JobSystem jobs;
        const auto r = (*db)->import_all(&jobs);
        for (const auto& m : r.messages) std::fprintf(stderr, "%s\n", m.c_str());
        if (r.failed) std::fprintf(stderr, "%zu asset(s) failed to import; they are counted at their source size\n", r.failed);
    }
    const assets::SizeAudit audit = assets::audit_sizes(**db);
    const bool only_unused = p.has("unused");
    if (p.has("json")) {
        json::Value arr = json::Value::array();
        for (const auto& s : audit.assets) {
            if (only_unused && !s.unused) continue;
            json::Value v = json::Value::object();
            v.set("path", json::Value(s.path));
            v.set("uuid", json::Value(s.uuid.to_string()));
            v.set("kind", json::Value(std::string(assets::to_string(s.kind))));
            v.set("packed_bytes", json::Value(static_cast<double>(s.packed_bytes)));
            v.set("source_bytes", json::Value(static_cast<double>(s.source_bytes)));
            v.set("cooked_bytes", json::Value(static_cast<double>(s.cooked_bytes)));
            v.set("cooked", json::Value(s.cooked));
            v.set("not_imported", json::Value(s.not_imported));
            v.set("users", json::Value(static_cast<double>(s.users)));
            v.set("unused", json::Value(s.unused));
            arr.push(std::move(v));
        }
        json::Value out = json::Value::object();
        out.set("assets", std::move(arr));
        out.set("packed_bytes", json::Value(static_cast<double>(audit.packed_bytes)));
        out.set("source_bytes", json::Value(static_cast<double>(audit.source_bytes)));
        out.set("unused_bytes", json::Value(static_cast<double>(audit.unused_bytes)));
        out.set("unused", json::Value(static_cast<double>(audit.unused)));
        out.set("not_imported", json::Value(static_cast<double>(audit.not_imported)));
        std::printf("%s\n", json::stringify(out, true).c_str());
        return 0;
    }
    const auto mb = [](std::uint64_t b) { return memory::format_bytes(static_cast<double>(b)); };
    std::printf("%s in %zu assets before pack compression (sources %s)\n", mb(audit.packed_bytes).c_str(), audit.assets.size(),
                mb(audit.source_bytes).c_str());
    std::printf("%zu unused: %s\n", audit.unused, mb(audit.unused_bytes).c_str());
    if (audit.not_imported)
        std::printf("%zu texture/model asset(s) not imported yet are counted at their source size (add --import)\n", audit.not_imported);
    if (!only_unused) {
        std::printf("\nby kind:\n");
        std::vector<std::size_t> kinds;
        for (std::size_t k = 0; k < audit.kind_bytes.size(); ++k)
            if (audit.kind_count[k]) kinds.push_back(k);
        std::ranges::sort(kinds, [&](std::size_t x, std::size_t y) { return audit.kind_bytes[x] > audit.kind_bytes[y]; });
        for (const std::size_t k : kinds)
            std::printf("  %-14s %10s  %zu\n", assets::to_string(static_cast<assets::AssetKind>(k)), mb(audit.kind_bytes[k]).c_str(),
                        audit.kind_count[k]);
    }
    std::printf("\n%s:\n", only_unused ? "unused assets, largest first" : "largest assets");
    std::size_t shown = 0;
    for (const auto& s : audit.assets) {
        if (only_unused && !s.unused) continue;
        if (shown++ == top) break;
        std::printf("  %10s  %-14s %s%s%s\n", mb(s.packed_bytes).c_str(), assets::to_string(s.kind), s.path.c_str(),
                    s.unused ? (s.used_only_by_unused ? "  (unused: only unused assets refer to it)" : "  (unused)") : "",
                    s.not_imported ? "  (not imported)" : "");
    }
    return 0;
}

int cmd_find(const std::vector<std::string>& a) {
    cli::Parser p("gamut find", "Search (and optionally replace) text in the project's scripts, scenes and other text files");
    p.positional("project", "project folder", true)
        .positional("text", "text or, with --regex, ECMAScript regular expression to find", true)
        .flag("regex", "treat the text as a regular expression")
        .flag("case", "match case (default: ignore ASCII case)")
        .flag("word", "whole words only")
        .option("include", "comma-separated file filters, e.g. *.luau,*.vscene")
        .option("max", "stop after this many matches", "10000")
        .option("replace", "replace each match with this text ($1..$9 with --regex)")
        .flag("write", "with --replace: rewrite the files (otherwise only show what would change)")
        .flag("json", "print the matches as JSON");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help()), 2;
    text_search::Options o;
    o.query = p.get("text");
    o.regex = p.has("regex");
    o.match_case = p.has("case");
    o.whole_word = p.has("word");
    const std::string include = p.get("include");
    for (std::string_view inc = include; !inc.empty();) {
        const auto comma = inc.find(',');
        if (auto f = inc.substr(0, comma); !f.empty()) o.include.emplace_back(f);
        if (comma == std::string_view::npos) break;
        inc.remove_prefix(comma + 1);
    }
    std::size_t max = 0;
    const std::string max_text = p.get("max");
    if (const auto res = std::from_chars(max_text.data(), max_text.data() + max_text.size(), max);
        res.ec != std::errc{} || res.ptr != max_text.data() + max_text.size() || max == 0)
        return error("--max must be a positive number"), 2;
    o.max_matches = max;
    if (p.has("write") && !p.has("replace")) return error("--write needs --replace"), 2;
    const fs::Path root = p.get("project");
    auto r = text_search::find_in_files(root, o);
    if (!r) return error(r.error().message), 2;
    if (p.has("json")) {
        json::Value arr = json::Value::array();
        for (const auto& m : r->matches) {
            json::Value v = json::Value::object();
            v.set("file", json::Value(m.file));
            v.set("line", json::Value(static_cast<double>(m.line)));
            v.set("column", json::Value(static_cast<double>(m.column)));
            v.set("character", json::Value(static_cast<double>(m.character)));
            v.set("length", json::Value(static_cast<double>(m.length)));
            v.set("text", json::Value(m.text));
            arr.push(std::move(v));
        }
        json::Value out = json::Value::object();
        out.set("matches", std::move(arr));
        out.set("files_searched", json::Value(static_cast<double>(r->files_searched)));
        out.set("files_matched", json::Value(static_cast<double>(r->files_matched)));
        out.set("truncated", json::Value(r->truncated));
        out.set("lines_skipped", json::Value(static_cast<double>(r->lines_skipped)));
        std::printf("%s\n", json::stringify(out, true).c_str());
    } else {
        for (const auto& m : r->matches) std::printf("%s:%u:%u: %s\n", m.file.c_str(), m.line, m.character, m.text.c_str());
        std::fprintf(stderr, "%zu match%s in %zu of %zu files%s\n", r->matches.size(), r->matches.size() == 1 ? "" : "es",
                     r->files_matched, r->files_searched, r->truncated ? " (stopped at --max)" : "");
    }
    if (r->lines_skipped > 0)
        std::fprintf(stderr, "skipped %zu line%s too complex for the regular expression (it gave up)\n", r->lines_skipped,
                     r->lines_skipped == 1 ? "" : "s");
    if (p.has("replace")) {
        if (!p.has("write")) {
            std::fprintf(stderr, "preview only: add --write to replace them\n");
        } else {
            auto rep = text_search::replace_in_files(root, o, p.get("replace"));
            if (!rep) return error(rep.error().message), 2;
            for (const auto& e : rep->errors) std::fprintf(stderr, "gamut: %s\n", e.c_str());
            std::fprintf(stderr, "replaced %zu match%s in %zu file%s\n", rep->replacements, rep->replacements == 1 ? "" : "es",
                         rep->files.size(), rep->files.size() == 1 ? "" : "s");
            if (!rep->errors.empty()) return 2;
        }
    }
    return r->matches.empty() ? 1 : 0;
}

int cmd_lock(const std::vector<std::string>& a) {
    cli::Parser p("gamut lock", "List the Git LFS locks on the project's remote, or lock / unlock one file");
    p.positional("project", "project folder", true)
        .positional("path", "repository-relative file to lock (omit to list every lock)")
        .flag("unlock", "release the lock on `path` instead")
        .flag("force", "with --unlock: release someone else's lock (the server decides)")
        .flag("json", "print the lock list as JSON");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    const fs::Path root = p.get("project");
    if (p.has("path")) {
        if (p.has("unlock")) {
            if (auto st = project::vcs_unlock(root, p.get("path"), p.has("force")); !st) return error(st.error().message);
            return std::printf("unlocked %s\n", p.get("path").c_str()), 0;
        }
        auto l = project::vcs_lock(root, p.get("path"));
        if (!l) return error(l.error().message);
        return std::printf("locked %s%s\n", l->path.c_str(), l->id.empty() ? "" : (" (id " + l->id + ")").c_str()), 0;
    }
    if (p.has("unlock")) return error("--unlock needs a path");
    auto locks = project::vcs_locks(root);
    if (!locks) return error(locks.error().message);
    if (p.has("json")) {
        json::Value arr = json::Value::array();
        for (const auto& l : *locks) {
            json::Value o = json::Value::object();
            o.set("id", json::Value(l.id));
            o.set("path", json::Value(l.path));
            o.set("owner", json::Value(l.owner));
            o.set("locked_at", json::Value(l.locked_at));
            o.set("ours", json::Value(l.ours));
            arr.push(std::move(o));
        }
        return std::printf("%s\n", json::stringify(arr, true).c_str()), 0;
    }
    if (locks->empty()) return std::printf("no files are locked\n"), 0;
    for (const auto& l : *locks)
        std::printf("%-6s %-40s %s %s\n", l.ours ? "yours" : "theirs", l.path.c_str(), l.owner.c_str(), l.locked_at.c_str());
    return 0;
}

int cmd_merge_install(const std::vector<std::string>& a) {
    cli::Parser p("gamut merge install", "Route Gamut files to `gamut merge` in this project's git repository");
    p.positional("project", "project folder (default: current folder)");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help());
    std::error_code ec;
    const fs::Path root = std::filesystem::absolute(p.has("project") ? fs::Path(p.get("project")) : fs::Path("."), ec);
    if (ec || !std::filesystem::is_directory(root, ec)) return error("not a folder: " + root.string());
    auto r = project::install_merge_driver(root, fs::executable_path());
    if (!r) return error(r.error().message);
    std::printf("%s .gitattributes\n%s\n", r->attributes_changed ? "updated" : "kept", r->message.c_str());
    return r->git_configured ? 0 : 1;
}

// Line-based fallback when a side is not a JSON document: git's own merge with conflict markers.
int merge_text_fallback(const std::string& base, const std::string& ours, const std::string& theirs, const std::string& output) {
    auto git = process::find_executable("git");
    if (!git) return 2;
    process::LaunchOptions o;
    o.args = {*git, "merge-file", "-p", "-L", "ours", "-L", "base", "-L", "theirs", ours, base, theirs};
    o.discard_stderr = true;
    auto child = process::ChildProcess::spawn(o);
    if (!child) return 2;
    std::string text;
    for (;;) {
        auto line = (*child)->read_line(30000);
        if (!line || !*line) break;
        text += **line;
        text += '\n';
    }
    const auto code = (*child)->wait(30000);
    if (!code || *code < 0 || *code > 127) return 2;
    if (!fs::write_text_atomic(output, text)) return 2;
    return *code == 0 ? 0 : 1;
}

int cmd_merge(const std::vector<std::string>& a) {
    if (!a.empty() && a[0] == "install") return cmd_merge_install(std::vector<std::string>(a.begin() + 1, a.end()));
    cli::Parser p("gamut merge",
                  "Three-way merge of scenes, prefabs and other Gamut JSON files by object and field (git merge driver)");
    p.positional("base", "common ancestor (may be empty or missing when both sides added the file)", true)
        .positional("ours", "our version (git's %A)", true)
        .positional("theirs", "their version (git's %B)", true)
        .option("output", "write the merged document here (default: overwrite <ours>)")
        .option("prefer", "value kept at a conflict: ours or theirs", "ours")
        .option("report", "write the conflicts as JSON to this file")
        .option("name", "file name to show in messages (git's %P)")
        .flag("dry-run", "report conflicts without writing anything");
    if (wants_help(a)) return std::printf("%s", p.help().c_str()), 0;
    if (auto st = p.parse(a); !st) return error(st.error().message + "\n" + p.help()), 2;
    const std::string prefer = p.get("prefer");
    if (prefer != "ours" && prefer != "theirs") return error("--prefer must be ours or theirs"), 2;
    const std::string output = p.has("output") ? p.get("output") : p.get("ours");
    const std::string label = p.has("name") ? p.get("name") : p.get("ours");

    auto read_doc = [](const std::string& path, bool optional, json::Value& out, std::string& why) {
        std::error_code ec;
        if (optional && !std::filesystem::exists(path, ec)) return true;
        auto text = fs::read_text(path);
        if (!text) return why = text.error().message, false;
        if (optional && text->find_first_not_of(" \t\r\n") == std::string::npos) return true;
        auto doc = json::parse(*text);
        if (!doc) return why = path + ": " + doc.error().message, false;
        out = std::move(*doc);
        return true;
    };
    json::Value base, ours, theirs;
    std::string why;
    if (!read_doc(p.get("base"), true, base, why) || !read_doc(p.get("ours"), false, ours, why) ||
        !read_doc(p.get("theirs"), false, theirs, why)) {
        std::fprintf(stderr, "gamut merge: %s is not a JSON document (%s); falling back to a line merge\n", label.c_str(), why.c_str());
        if (p.has("dry-run")) return 2;
        return merge_text_fallback(p.get("base"), p.get("ours"), p.get("theirs"), output);
    }
    scene::MergeOptions options;
    options.prefer = prefer == "theirs" ? scene::MergePrefer::Theirs : scene::MergePrefer::Ours;
    auto r = scene::merge_documents(base, ours, theirs, options);
    if (!r) return error(label + ": " + r.error().message), 2;
    const auto& st = r->stats;
    if (!p.has("dry-run")) {
        if (auto w = fs::write_text_atomic(output, json::stringify(r->merged, true) + "\n"); !w)
            return error("cannot write " + output + ": " + w.error().message), 2;
    }
    if (p.has("report")) {
        if (auto w = fs::write_text_atomic(p.get("report"), json::stringify(scene::merge_report(*r), true) + "\n"); !w)
            return error("cannot write " + p.get("report") + ": " + w.error().message), 2;
    }
    if (r->clean()) {
        std::printf("gamut merge: %s merged cleanly (%zu changes from ours, %zu from theirs, %zu objects added, %zu removed)\n",
                    label.c_str(), st.changes_from_ours, st.changes_from_theirs, st.elements_added, st.elements_removed);
        return 0;
    }
    std::fprintf(stderr, "gamut merge: %s has %zu conflict(s); kept %s at each:\n%s", label.c_str(), r->conflicts.size(),
                 prefer.c_str(), scene::describe_conflicts(r->conflicts).c_str());
    std::fprintf(stderr, "Review them, then `git add` the file. To take the other side everywhere, run\n"
                         "  gamut merge <base> <ours> <theirs> --prefer %s\n",
                 prefer == "ours" ? "theirs" : "ours");
    return 1;
}
} // namespace

int main(int argc, char** argv) {
#ifdef SIGPIPE
    // A closed stdout (a pipeline reader that already exited) must not kill a running server
    // or client; writes then fail quietly instead.
    std::signal(SIGPIPE, SIG_IGN);
#endif
    if (argc < 2) return std::fprintf(stderr, "%s", kUsage), 2;
    const std::string cmd = argv[1];
    const auto args = rest(argc, argv);
    // Crash reports and session logs (ADR-0072). Only long-running commands keep a log file.
    std::unique_ptr<crash::Session> session;
    if (cmd != "version" && cmd != "--version" && cmd != "help" && cmd != "--help" && cmd != "-h" && cmd != "templates") {
        crash::Options co;
        co.app = "gamut";
        co.log_file = cmd == "run" || cmd == "serve" || cmd == "simulate" || cmd == "crash-test";
        if (auto s = crash::Session::start(co)) session = std::move(*s);
        else std::fprintf(stderr, "gamut: warning: crash reporting is off: %s\n", s.error().message.c_str());
    }
    if (cmd == "new") return cmd_new(args);
    if (cmd == "templates") return cmd_templates();
    if (cmd == "info") return cmd_info(args);
    if (cmd == "import") return cmd_import(args);
    if (cmd == "run") return cmd_run(args);
    if (cmd == "profile-watch") return cmd_profile_watch(args);
    if (cmd == "face-listen") return cmd_face_listen(args);
    if (cmd == "simulate") return cmd_simulate(args);
    if (cmd == "test") return cmd_test(args);
    if (cmd == "serve") return cmd_serve(args);
    if (cmd == "debug-adapter") return cmd_debug_adapter(args);
    if (cmd == "check") return cmd_check(args);
    if (cmd == "strings") return cmd_strings(args);
    if (cmd == "strings-sheet") return cmd_strings_sheet(args);
    if (cmd == "migrate") return cmd_migrate(args);
    if (cmd == "compare") return cmd_compare(args);
    if (cmd == "compute") return gamut::compute::run_cli(args, std::cout, std::cerr);
    if (cmd == "photo") return cmd_photo(args);
    if (cmd == "plugins") return cmd_plugins(args);
    if (cmd == "export") return cmd_export(args);
    if (cmd == "pack") return cmd_pack(args);
    if (cmd == "diagnose") return cmd_diagnose(args);
    if (cmd == "world") return cmd_world(args);
    if (cmd == "hlod") return cmd_hlod(args);
    if (cmd == "bake-lighting") return cmd_bake_lighting(args);
    if (cmd == "pathtrace") return cmd_pathtrace(args);
    if (cmd == "library") return cmd_library(args);
    if (cmd == "crash-test") return cmd_crash_test(args);
    if (cmd == "merge") return cmd_merge(args);
    if (cmd == "ci") return cmd_ci(args);
    if (cmd == "lock") return cmd_lock(args);
    if (cmd == "find") return cmd_find(args);
    if (cmd == "size") return cmd_size(args);
    if (cmd == "script-api") return cmd_script_api(args);
    if (cmd == "prefab") return cmd_prefab(args);
    if (cmd == "groom-import") return cmd_groom_import(args);
    if (cmd == "groom-fit") return cmd_groom_fit(args);
    if (cmd == "terrain") return cmd_terrain(args);
    if (cmd == "character-check") return cmd_character_check(args);
    if (cmd == "body") return cmd_body(args);
    if (cmd == "human") return cmd_human(args);
    if (cmd == "skeleton") return cmd_skeleton(args);
    if (cmd == "sprites") return cmd_sprites(args);
    if (cmd == "tilemap") return cmd_tilemap(args);
    if (cmd == "version" || cmd == "--version")
        return std::printf("Gamut %s (script API %s)\n", build::version(), script::to_string(script::kScriptApiVersion).c_str()), 0;
    if (cmd == "help" || cmd == "--help" || cmd == "-h") return std::printf("%s", kUsage), 0;
    std::fprintf(stderr, "gamut: unknown command '%s'\n\n%s", cmd.c_str(), kUsage);
    return 2;
}
