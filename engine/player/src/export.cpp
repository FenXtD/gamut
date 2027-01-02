// SPDX-License-Identifier: Apache-2.0
#include "gamut/groom/component.hpp"
#include "gamut/graph/procedural_graph.hpp"
#include "gamut/player/export.hpp"
#include "gamut/player/bundle.hpp"
#include "gamut/render/image.hpp"
#include "gamut/player/player.hpp"
#include "gamut/plugin/plugin.hpp"
#include "gamut/animation/sprite.hpp"

#include "gamut/assets/database.hpp"
#include "gamut/assets/export_profile.hpp"
#include "gamut/assets/material.hpp"
#include "gamut/assets/shipped_textures.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/core/build_info.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/json.hpp"
#include "gamut/core/log.hpp"
#include "gamut/core/pack.hpp"
#include "gamut/gameplay/curve.hpp"
#include "gamut/gameplay/data_table.hpp"
#include "gamut/gameplay/dialogue.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/project/project.hpp"
#include "gamut/terrain/terrain.hpp"
#include "gamut/runtime/surface_shader.hpp"
#include "gamut/runtime/eye_shading.hpp"
#include "gamut/runtime/wrinkle_shading.hpp"
#include "gamut/render/impostor.hpp"
#include "gamut/shadercompiler/shader_compiler.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/ai/ai.hpp"
#include "gamut/sequencer/sequencer.hpp"
#include "gamut/script/script.hpp"
#include "gamut/world/world.hpp"

#include <algorithm>
#include <utility>
#include <cctype>
#include <format>
#include <optional>
#include <set>

namespace gamut::player {
namespace {

namespace sfs = std::filesystem;

std::string entity_label(const scene::Scene& s, scene::Entity e) {
    const auto* n = s.world().get<scene::Name>(e);
    return n ? n->value : std::string("<unnamed>");
}

fs::Path default_player() {
#if defined(_WIN32)
    return fs::executable_dir() / "gamut_player.exe";
#else
    return fs::executable_dir() / "gamut_player";
#endif
}

std::string html_escape(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '&') out += "&amp;";
        else out += c;
    }
    return out;
}

} // namespace

bool holds_previous_export(const fs::Path& folder) {
    std::error_code ec;
    if (sfs::is_regular_file(folder / "export.json", ec)) return true;
    for (const auto& entry : sfs::directory_iterator(folder, ec))
        if ((entry.path().extension() == ".app" && sfs::is_regular_file(entry.path() / "Contents" / "Resources" / "export.json", ec)) ||
            entry.path().extension() == ".AppImage")
            return true;
    return false;
}

std::string executable_base_name(std::string_view project_name) {
    // Letters, digits and '-' are kept; '.' only between two alphanumerics (so "v1.2" survives
    // but "../x" cannot form a relative path); every other run of characters becomes one '_'.
    const auto alnum = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
    std::string out;
    bool pending_sep = false;
    for (std::size_t i = 0; i < project_name.size(); ++i) {
        const char c = project_name[i];
        const bool keep = alnum(c) || c == '-' ||
                          (c == '.' && i > 0 && i + 1 < project_name.size() && alnum(project_name[i - 1]) && alnum(project_name[i + 1]));
        if (!keep) {
            pending_sep = true;
            continue;
        }
        if (pending_sep && !out.empty()) out.push_back('_');
        pending_sep = false;
        out.push_back(c);
    }
    if (out.size() > 64) out.resize(64);
    if (out.empty()) return "Game";
    // Windows reserves device names (CON, PRN, AUX, NUL, COM1-9, LPT1-9) with any extension, in
    // any case, so "Con.exe" cannot be created; suffix the part before the first dot (ADR-1389).
    const std::string_view stem = std::string_view(out).substr(0, out.find('.'));
    const auto starts = [&](std::string_view name) { // case-insensitive prefix of the stem
        return stem.size() >= name.size() && std::equal(name.begin(), name.end(), stem.begin(), [](char n, char c) {
                   return n == std::toupper(static_cast<unsigned char>(c));
               });
    };
    const bool device = (stem.size() == 3 && (starts("CON") || starts("PRN") || starts("AUX") || starts("NUL"))) ||
                        (stem.size() == 4 && (starts("COM") || starts("LPT")) && stem[3] >= '1' && stem[3] <= '9');
    if (device) out.insert(stem.size(), "_");
    return out;
}

std::string resolve_export_target(std::string_view target, bool include_player) {
    if (target.empty() || target == "auto") return include_player ? "desktop" : "all";
    return std::string(target);
}

namespace {
// ADR-1529: compiles what the player would compile at run time into `dir`, keyed exactly as the
// player's own compile_glsl calls are (same names, backends and sources).
std::size_t bake_shader_cache(const assets::AssetDatabase& db, const fs::Path& dir, std::string_view os) {
    namespace sfs = std::filesystem;
    std::error_code ec;
    sfs::remove_all(dir, ec);
    sfs::create_directories(dir, ec);
    const shadercompiler::ScopedBakeDirectory scope(dir);
    // macOS players use Metal; the others Vulkan (and D3D12, which reads the same SPIR-V entries)
    // plus the OpenGL ES fallback. Follows the export's platform, not the host (ADR-2623).
    const std::vector<rhi::Backend> backends =
        os == "macos" ? std::vector<rhi::Backend>{rhi::Backend::Metal} : std::vector<rhi::Backend>{rhi::Backend::Vulkan, rhi::Backend::GLES};
    std::vector<std::pair<std::string, std::string>> sources; // name, code
    for (const assets::AssetRecord& r : db.records()) {
        if (r.kind != assets::AssetKind::Shader) continue;
        if (auto code = runtime::load_surface_shader_code(db, r.uuid)) sources.emplace_back(r.path, std::move(code).value());
    }
    sources.emplace_back("terrain", std::string(terrain::terrain_surface_code(false)));
    sources.emplace_back("terrain", std::string(terrain::terrain_surface_code(true)));
    sources.emplace_back("eye", std::string(runtime::eye_surface_code()));
    sources.emplace_back("wrinkles", std::string(runtime::wrinkle_surface_code()));
    sources.emplace_back("impostor", std::string(render::impostor_surface_code()));
    for (const rhi::Backend b : backends)
        for (const auto& [name, code] : sources) (void)runtime::compile_surface_program(code, name, b); // failures: not cached
    std::size_t n = 0;
    for (sfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".vxsc") ++n;
    if (n == 0) sfs::remove_all(dir, ec);
    return n;
}
} // namespace

std::string_view export_stage_label(ExportStage stage) noexcept {
    switch (stage) {
    case ExportStage::Starting: return "Starting";
    case ExportStage::Importing: return "Importing assets";
    case ExportStage::Packing: return "Packing assets";
    case ExportStage::Checking: return "Checking scenes and assets";
    case ExportStage::Writing: return "Writing the pack";
    case ExportStage::Player: return "Copying the player";
    case ExportStage::Shaders: return "Compiling shaders";
    case ExportStage::Finishing: return "Finishing";
    case ExportStage::Count: break;
    }
    return "Exporting";
}

float ExportProgress::fraction() const noexcept {
    // Start of each stage on the 0..1 bar; packing (texture compression) and shaders dominate.
    static constexpr float kStart[] = {0.0f, 0.02f, 0.10f, 0.55f, 0.65f, 0.75f, 0.80f, 0.97f, 1.0f};
    const auto i = static_cast<std::size_t>(stage.load());
    if (i >= static_cast<std::size_t>(ExportStage::Count)) return 1.0f;
    const std::uint32_t t = total.load(), d = done.load();
    const float within = t ? std::min(1.0f, static_cast<float>(d) / static_cast<float>(t)) : 0.0f;
    return kStart[i] + (kStart[i + 1] - kStart[i]) * within;
}

Result<ExportReport> export_game(const ExportOptions& o) {
    ExportProgress* const prog = o.progress;
    const auto stage = [prog](ExportStage st, std::size_t total = 0) {
        if (!prog) return;
        prog->done = 0;
        prog->total = static_cast<std::uint32_t>(total);
        prog->stage = st;
    };
    const auto tick = [prog] {
        if (prog) prog->done.fetch_add(1, std::memory_order_relaxed);
    };
    const auto cancelled = [prog] { return prog && prog->cancel.load(std::memory_order_relaxed); };
    const auto cancel_error = [] { return make_error(ErrorCode::Cancelled, "export cancelled; nothing was written"); };
    project::register_components();
    auto proj = project::Project::open(o.project);
    if (!proj) return std::move(proj).error();
    if (o.output.empty()) return make_error(ErrorCode::InvalidArgument, "export needs an output folder");

    // Refuse to write into an unrelated non-empty folder; re-exporting over a previous export is fine.
    std::error_code ec;
    const fs::Path out = sfs::absolute(o.output, ec).lexically_normal();
    if (const std::string inside = out.lexically_relative(proj->root()).generic_string();
        !inside.empty() && inside != ".." && !inside.starts_with("../")) // "..out" is inside (ADR-1395)
        return make_error(ErrorCode::InvalidArgument, "export folder must be outside the project folder");
    if (sfs::exists(out, ec)) {
        if (!sfs::is_directory(out, ec)) return make_error(ErrorCode::AlreadyExists, out.string() + " exists and is not a folder");
        if (!sfs::is_empty(out, ec) && !holds_previous_export(out))
            return make_error(ErrorCode::AlreadyExists, "export folder is not empty and holds no previous export: " + out.string());
    }

    const bool web = o.target == "web"; // ADR-0902: a folder to put on a web server
    if ((!o.sign_command.empty() || !o.notarize_command.empty()) && (!o.include_player || web))
        return make_error(ErrorCode::InvalidArgument, "sign and notarize commands need a desktop export with the player (ADR-2622)");
    // The OS the export is for (ADR-2623): named, else the player's, else this one.
    std::string target_os = resolve_export_platform(o.platform);
    if (target_os.empty())
        return make_error(ErrorCode::InvalidArgument, "platform must be auto, windows, macos or linux, not '" + o.platform + "'");
    const bool named_platform = !o.platform.empty() && o.platform != "auto" && o.platform != "host";
    // In auto mode a macOS bundle or an AppImage names the OS too (a stand-in player has no header).
    if (!named_platform && o.bundle == "app") target_os = "macos";
    if (!named_platform && o.bundle == "appimage") target_os = "linux";
    std::string target_arch = target_os == build::platform() ? build::architecture() : "unknown";
    if (o.include_player && !web && !o.player_executable.empty()) {
        if (auto detected = detect_executable_platform(o.player_executable)) {
            if ((named_platform || o.bundle == "app" || o.bundle == "appimage") && detected->os != target_os)
                return make_error(ErrorCode::InvalidArgument, std::format("the player {} is built for {}, not {}", o.player_executable.string(),
                                                                          detected->os, target_os));
            target_os = detected->os;
            target_arch = detected->arch;
        }
    }
    if (web && named_platform) return make_error(ErrorCode::InvalidArgument, "a web export runs in any browser; it takes no platform");
    const bool cross = target_os != build::platform();
    if (cross && o.include_player && !web && o.player_executable.empty())
        return make_error(ErrorCode::InvalidArgument,
                          std::format("an export for {} needs the {} player (--player), built for it (ADR-2623)", target_os, target_os));
    const std::string bundle_mode = web && (o.bundle.empty() || o.bundle == "auto") ? std::string("none")
                                                                                    : resolve_export_bundle(o.bundle, o.include_player, target_os);
    if (bundle_mode == "app" && target_os != "macos")
        return make_error(ErrorCode::InvalidArgument, std::format("an app bundle is for macOS, not {}", target_os));
    if (bundle_mode == "appimage" && target_os != "linux")
        return make_error(ErrorCode::InvalidArgument, std::format("an AppImage is for Linux, not {}", target_os));
    if (web && bundle_mode != "none") return make_error(ErrorCode::InvalidArgument, "a web export cannot be an app bundle or AppImage");
    const fs::Path web_player = o.player_executable.empty() ? fs::executable_dir() / "web" : o.player_executable;
    if (web && o.include_player) // checked before anything is written, so a failed export leaves no folder behind
        for (const char* f : {"gamut_web.html", "gamut_web.js", "gamut_web.wasm"})
            if (!sfs::is_regular_file(web_player / f, ec))
                return make_error(ErrorCode::NotFound,
                                  std::format("web player not found: {} (build apps/web with Emscripten, see docs/WEB.md)", (web_player / f).string()));
    if (bundle_mode.empty())
        return make_error(ErrorCode::InvalidArgument, "bundle must be auto, app, appimage or none, not '" + o.bundle + "'");
    if (bundle_mode != "none" && !o.include_player)
        return make_error(ErrorCode::InvalidArgument, "an app bundle or AppImage needs the player (include_player)");
    const bool appimage = bundle_mode == "appimage";
    std::string appimage_tool;
    if (appimage) { // fail before the slow part when the tool is missing
        auto tool = find_appimagetool();
        if (!tool) return std::move(tool).error();
        appimage_tool = std::move(tool).value();
    }
    const std::string exe_base =
        o.executable_name.empty() ? executable_base_name(proj->settings().name) : executable_base_name(o.executable_name);
    // Where the pack, manifest and notices go (`res`) and where the player goes (`exe_dir`).
    // AppImage (ADR-0439): an AppDir with everything in usr/bin, packed by appimagetool.
    const fs::Path bundle_dir = bundle_mode == "app" ? out / (exe_base + ".app") : fs::Path{};
    const fs::Path app_dir = appimage ? out / (exe_base + ".AppDir") : fs::Path{};
    const fs::Path res = appimage ? app_dir / "usr" / "bin" : bundle_dir.empty() ? out : bundle_dir / "Contents" / "Resources";
    const fs::Path exe_dir = appimage ? res : bundle_dir.empty() ? out : bundle_dir / "Contents" / "MacOS";

    ExportReport report;
    report.bundle = bundle_dir;
    if (cancelled()) return cancel_error();
    stage(ExportStage::Importing);
    auto db = assets::AssetDatabase::open(proj->root());
    if (!db) return std::move(db).error();
    const auto imported = (*db)->import_all();
    if (cancelled()) return cancel_error();
    if (imported.failed) {
        std::string msg = std::format("{} asset(s) failed to import", imported.failed);
        for (const auto& m : imported.messages) msg += "\n  " + m;
        return make_error(ErrorCode::ParseError, msg);
    }
    for (const auto& m : imported.messages) report.warnings.push_back(m);

    // Textures of linear-filtered materials are 3D surfaces: they may be block-compressed at
    // export (ADR-0435). Sprites, UI and pixel-art (nearest-filtered) textures stay exact. The
    // same pass previews shipped textures in Studio (ADR-0501); both share .gamut/export_cache.
    auto shipping = assets::ShippedTextures::create(**db, resolve_export_target(o.target, o.include_player), o.compress_textures);
    if (!shipping) return std::move(shipping).error();
    const assets::TextureExportProfile* profile = &(*shipping)->profile();
    report.target = profile->target;
    assets::TextureProfileStats profile_stats;
    pack::PackWriter pw;
    std::vector<std::string> errors;
    GAMUT_TRY_STATUS(pw.add_file("gamut.project", proj->file()));
    // The window icon (ADR-0433) verbatim, beside any cooked copy the asset pass adds.
    if (const std::string& icon = proj->settings().window_icon; !icon.empty()) {
        if (auto st = pw.add_file(std::string(kPackedWindowIcon), proj->root() / icon); !st)
            errors.push_back(std::format("window.icon {}: {}", icon, st.error().message));
    }

    // Assets: cooked form for imported kinds, verbatim bytes for everything else.
    std::set<std::string> asset_paths;
    std::vector<std::pair<std::uint64_t, std::string>> shipped_sizes; // for the texture budget (ADR-1648)
    const std::vector<std::string> project_scenes = proj->scenes(); // targets of scene.load
    stage(ExportStage::Packing, (*db)->records().size());
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (cancelled()) return cancel_error();
        tick();
        asset_paths.insert(r.path);
        if (r.importer == "texture" || r.importer == "gltf") {
            const fs::Path cooked = (*db)->cooked_path(r.uuid);
            auto bytes = fs::read_binary(cooked);
            if (!bytes) {
                errors.push_back(std::format("{}: cooked data unavailable: {}", r.path, bytes.error().message));
                continue;
            }
            report.cooked_bytes_in += bytes->size();
            Result<std::vector<std::uint8_t>> shipped = (*shipping)->ship(r, *bytes, &profile_stats);
            if (!shipped) {
                errors.push_back(std::format("{}: export profile '{}': {}", r.path, profile->target, shipped.error().message));
                continue;
            }
            bytes = std::vector<std::uint8_t>{};
            report.cooked_bytes_out += shipped->size();
            shipped_sizes.emplace_back(shipped->size(), r.path);
            if (auto st = pw.add(std::format(".gamut/cache/{}.vcooked", r.uuid.to_string()), *shipped); !st) {
                errors.push_back(std::format("{}: {}", r.path, st.error().message));
                continue;
            }
            if (r.importer == "gltf") {
                // Animation reads only the skeleton; ship it separately (AssetDatabase::load_model_skeleton).
                auto sidecar = assets::make_skeleton_sidecar(*shipped);
                if (!sidecar) {
                    errors.push_back(std::format("{}: skeleton: {}", r.path, sidecar.error().message));
                    continue;
                }
                if (auto st = pw.add(std::format(".gamut/cache/{}.vskel", r.uuid.to_string()), *sidecar); !st) {
                    errors.push_back(std::format("{}: {}", r.path, st.error().message));
                    continue;
                }
            }
            ++report.cooked_assets;
            continue;
        }
        const fs::Path src = (*db)->source_path(r);
        if (r.kind == assets::AssetKind::Script) {
            auto raw = fs::read_text(src);
            if (!raw) {
                errors.push_back(std::format("{}: {}", r.path, raw.error().message));
                continue;
            }
            auto text = script::luau_source(r.path, std::move(*raw));
            if (!text) {
                errors.push_back(text.error().message);
                continue;
            }
            if (auto st = script::check_syntax(*text, r.path); !st) {
                errors.push_back(st.error().message);
                continue;
            }
            for (const std::string& target : script::scene_references(*text))
                if (std::find(project_scenes.begin(), project_scenes.end(), target) == project_scenes.end())
                    errors.push_back(std::format("{}: scene.load(\"{}\") names a scene that does not exist", r.path, target));
        }
        if (auto st = pw.add_file("assets/" + r.path, src); !st) errors.push_back(std::format("{}: {}", r.path, st.error().message));
    }
    GAMUT_TRY_STATUS(pw.add_text(".gamut/assets.index.json", json::stringify((*db)->index_json(), false)));

    // Texture budget (ADR-1648, ADR-2499): going over rendering.texture_budget_mb fails the export,
    // naming the largest cooked textures and models, unless the caller allows it (then a warning).
    if (const double mb = proj->settings().texture_budget_mb; mb > 0.0) {
        report.texture_budget_bytes = static_cast<std::uint64_t>(mb * 1e6 + 0.5);
        report.over_texture_budget = report.cooked_bytes_out > report.texture_budget_bytes;
        if (report.over_texture_budget) {
            std::sort(shipped_sizes.begin(), shipped_sizes.end(),
                      [](const auto& x, const auto& y) { return x.first != y.first ? x.first > y.first : x.second < y.second; });
            std::string largest;
            for (std::size_t i = 0; i < std::min<std::size_t>(5, shipped_sizes.size()); ++i)
                largest += std::format("{}{} ({:.2f} MB)", i ? ", " : "", shipped_sizes[i].second,
                                       static_cast<double>(shipped_sizes[i].first) / 1e6);
            std::string message = std::format("textures and models ship {:.2f} MB, over the project's texture budget of {:.2f} MB "
                                              "(rendering.texture_budget_mb, target '{}'); largest: {}",
                                              static_cast<double>(report.cooked_bytes_out) / 1e6, mb, report.target, largest);
            if (!o.allow_over_texture_budget)
                return make_error(ErrorCode::InvalidArgument,
                                  message + ". Shrink those assets, raise the budget in Project Settings, or allow it for this export "
                                            "(`gamut export --allow-over-budget`, Studio: Export Game > Advanced)");
            report.warnings.push_back(std::move(message));
        }
    }

    if (cancelled()) return cancel_error();
    stage(ExportStage::Checking, proj->scenes().size() + 1);
    // Prefabs: every prefab must load, with its nested prefabs and variant base (ADR-0270, all
    // packed above as ordinary assets); its scripts must exist.
    const scene::PrefabLoader prefab_loader = [assets = db->get()](const Uuid& asset) -> Result<scene::Prefab> {
        const assets::AssetRecord* rec = assets->find(asset);
        if (!rec || rec->kind != assets::AssetKind::Prefab)
            return make_error(ErrorCode::NotFound, "prefab asset " + asset.to_string() + " not found");
        return scene::load_prefab_file(assets->source_path(*rec));
    };
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Prefab) continue;
        auto src = script::read_prefab((*db)->assets_dir(), r.path, prefab_loader);
        if (!src) {
            errors.push_back(src.error().message);
            continue;
        }
        if (src->prefab.has_links()) {
            scene::PrefabResolveReport links;
            if (auto raw = scene::load_prefab_file((*db)->source_path(r)))
                (void)scene::resolve_prefab(*raw, prefab_loader, r.uuid, &links);
            for (const Uuid& missing : links.missing)
                errors.push_back(std::format("{}: uses prefab {} that no longer exists (nested instance or variant base)", r.path,
                                             missing.to_string()));
        }
        scene::Scene scene;
        if (auto e = scene::instantiate(scene, src->prefab, r.uuid); !e) {
            errors.push_back(std::format("{}: {}", r.path, e.error().message));
            continue;
        }
        scene.world().each<script::ScriptComponent>([&](scene::Entity e, script::ScriptComponent& c) {
            if (!c.script.empty() && !asset_paths.contains(c.script))
                errors.push_back(std::format("{}: entity '{}' uses missing script '{}'", r.path, entity_label(scene, e), c.script));
        });
    }

    // Materials: every material must parse; texture references must name texture assets.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Material) continue;
        auto m = (*db)->resolve_material(r.uuid); // also checks the parent chain
        if (!m) {
            errors.push_back(m.error().message);
            continue;
        }
        const auto refs = m->all_textures();
        for (std::size_t i = 0; i < refs.size(); ++i) {
            if (refs[i]->is_nil()) continue;
            const assets::AssetRecord* t = (*db)->find(*refs[i]);
            if (!t || t->kind != assets::AssetKind::Texture)
                errors.push_back(std::format("{}: {} texture {} does not exist", r.path, assets::kMaterialAllTextureNames[i],
                                             refs[i]->to_string()));
        }
        if (!m->shader.is_nil()) {
            const assets::AssetRecord* sh = (*db)->find(m->shader);
            if (!sh || sh->kind != assets::AssetKind::Shader)
                errors.push_back(std::format("{}: surface shader {} does not exist", r.path, m->shader.to_string()));
        }
    }

    // Surface shaders: every one must compile (for every backend the game may run on).
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Shader) continue;
        const std::string path = r.path;
        auto code = runtime::load_surface_shader_code(**db, r.uuid);
        if (!code) {
            const std::string& msg = code.error().message;
            errors.push_back(msg.starts_with(path) ? msg : std::format("{}: {}", path, msg));
            continue;
        }
        if (auto c = runtime::compile_surface_shader(*code, path, true); !c) errors.push_back(c.error().message);
    }

    // Sprite sheets: every one must parse and point at an existing texture.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::SpriteSheet) continue;
        if (auto sheet = (*db)->load_sprite_sheet(r.uuid); !sheet) errors.push_back(sheet.error().message);
    }

    // Tile sets: every one must parse and point at an existing texture.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Tileset) continue;
        if (auto ts = (*db)->load_tileset(r.uuid); !ts) errors.push_back(ts.error().message);
    }

    // Terrains: every heightfield must load (header, size and checksum).
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Terrain) continue;
        if (auto t = (*db)->load_terrain(r.uuid); !t) errors.push_back(t.error().message);
    }

    // Behaviour trees: every one must parse.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::BehaviorTree) continue;
        auto text = fs::read_text((*db)->source_path(r));
        if (!text) errors.push_back(std::format("{}: {}", r.path, text.error().message));
        else if (auto t = ai::BehaviorTree::parse(*text, r.path); !t) errors.push_back(std::format("{}: {}", r.path, t.error().message));
    }

    // Sequences: every one must parse.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Sequence) continue;
        auto text = fs::read_text((*db)->source_path(r));
        if (!text) errors.push_back(std::format("{}: {}", r.path, text.error().message));
        else if (auto q = sequencer::Sequence::parse(*text, r.path); !q) errors.push_back(std::format("{}: {}", r.path, q.error().message));
    }

    // Animation controllers: every one must parse.
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::AnimController) continue;
        auto text = fs::read_text((*db)->source_path(r));
        if (!text) errors.push_back(std::format("{}: {}", r.path, text.error().message));
        else if (auto c = animation::Controller::parse(*text, r.path); !c) errors.push_back(std::format("{}: {}", r.path, c.error().message));
    }

    // Data tables: every one must parse (ADR-1153).
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::DataTable) continue;
        auto text = fs::read_text((*db)->source_path(r));
        if (!text) errors.push_back(std::format("{}: {}", r.path, text.error().message));
        else if (auto t = gameplay::parse_data_table(*text, r.path); !t) errors.push_back(t.error().message);
    }

    // Curve assets: every one must parse (ADR-1158).
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Curve) continue;
        auto text = fs::read_text((*db)->source_path(r));
        if (!text) errors.push_back(std::format("{}: {}", r.path, text.error().message));
        else if (auto c = gameplay::parse_curve(*text, r.path); !c) errors.push_back(c.error().message);
    }

    // Strand grooms: every one must parse (ADR-1929).
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Groom) continue;
        auto text = fs::read_text((*db)->source_path(r));
        if (!text) errors.push_back(std::format("{}: {}", r.path, text.error().message));
        else if (auto g = groom::parse_groom(*text); !g) errors.push_back(std::format("{}: {}", r.path, g.error().message));
    }

    // Procedural graphs: every one must parse and validate (ADR-2686).
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::ProceduralGraph) continue;
        auto text = fs::read_text((*db)->source_path(r));
        if (!text) {
            errors.push_back(std::format("{}: {}", r.path, text.error().message));
            continue;
        }
        auto g = graph::parse_graph(*text);
        if (!g) {
            errors.push_back(std::format("{}: {}", r.path, g.error().message));
            continue;
        }
        g->domain = graph::GraphDomain::Procedural;
        for (const graph::GraphDiagnostic& d : graph::validate_procedural_graph(*g))
            if (d.severity == graph::GraphDiagnostic::Severity::Error)
                errors.push_back(std::format("{}: {}", r.path, d.message));
    }

    // Dialogue screenplays: every one must compile (ADR-0351).
    for (const assets::AssetRecord& r : (*db)->records()) {
        if (r.kind != assets::AssetKind::Dialogue) continue;
        auto text = fs::read_text((*db)->source_path(r));
        if (!text) errors.push_back(std::format("{}: {}", r.path, text.error().message));
        else if (auto d = gameplay::parse_dialogue(*text); !d) errors.push_back(std::format("{}: {}", r.path, d.error().message));
    }

    // Scenes: every scene must load; references to scripts and audio clips must resolve.
    std::vector<std::string> scenes = proj->scenes();
    if (std::find(scenes.begin(), scenes.end(), proj->settings().startup_scene) == scenes.end())
        scenes.push_back(proj->settings().startup_scene);
    std::set<std::string> packed_worlds;
    std::set<std::string> packed_lightmaps;
    if (prog) prog->total = static_cast<std::uint32_t>(scenes.size());
    for (std::size_t scene_index = 0; scene_index < scenes.size(); ++scene_index) {
        if (cancelled()) return cancel_error();
        tick();
        const std::string rel = scenes[scene_index]; // copy: streamed worlds append their cells
        auto path = proj->resolve(rel);
        if (!path) {
            errors.push_back(std::format("{}: {}", rel, path.error().message));
            continue;
        }
        scene::Scene scene;
        if (auto st = scene.load_file(*path); !st) {
            errors.push_back(std::format("{}: {}", rel, st.error().message));
            continue;
        }
        scene.world().each<scene::UnknownComponents>([&](scene::Entity e, scene::UnknownComponents& u) {
            for (const auto& [name, value] : u.components) {
                (void)value;
                report.warnings.push_back(std::format("{}: entity '{}' has unknown component '{}'", rel, entity_label(scene, e), name));
            }
        });
        scene.world().each<script::ScriptComponent>([&](scene::Entity e, script::ScriptComponent& c) {
            if (!c.script.empty() && !asset_paths.contains(c.script))
                errors.push_back(std::format("{}: entity '{}' uses missing script '{}'", rel, entity_label(scene, e), c.script));
        });
        scene.world().each<scene::MeshRendererComponent>([&](scene::Entity e, scene::MeshRendererComponent& c) {
            if (c.material_asset.is_nil()) return;
            const assets::AssetRecord* m = (*db)->find(c.material_asset);
            if (!m || m->kind != assets::AssetKind::Material)
                errors.push_back(std::format("{}: entity '{}' uses missing material {}", rel, entity_label(scene, e),
                                             c.material_asset.to_string()));
        });
        scene.world().each<animation::AnimatorComponent>([&](scene::Entity e, animation::AnimatorComponent& c) {
            if (!c.clip_source.is_nil()) {
                const assets::AssetRecord* m = (*db)->find(c.clip_source);
                if (!m || m->kind != assets::AssetKind::Model)
                    errors.push_back(std::format("{}: entity '{}' retargets clips from missing model {}", rel,
                                                 entity_label(scene, e), c.clip_source.to_string()));
            }
            if (c.controller.empty()) return;
            const assets::AssetRecord* r = (*db)->find_path(c.controller);
            if (!r || r->kind != assets::AssetKind::AnimController)
                errors.push_back(std::format("{}: entity '{}' uses missing animation controller '{}'", rel,
                                             entity_label(scene, e), c.controller));
        });
        scene.world().each<animation::SpriteAnimatorComponent>([&](scene::Entity e, animation::SpriteAnimatorComponent& c) {
            if (c.sheet.is_nil()) return;
            const assets::AssetRecord* s = (*db)->find(c.sheet);
            if (!s || s->kind != assets::AssetKind::SpriteSheet)
                errors.push_back(std::format("{}: entity '{}' uses missing sprite sheet {}", rel, entity_label(scene, e),
                                             c.sheet.to_string()));
        });
        scene.world().each<tilemap::TilemapComponent>([&](scene::Entity e, tilemap::TilemapComponent& c) {
            if (c.tileset.is_nil()) return;
            const assets::AssetRecord* t = (*db)->find(c.tileset);
            if (!t || t->kind != assets::AssetKind::Tileset)
                errors.push_back(std::format("{}: entity '{}' uses missing tile set {}", rel, entity_label(scene, e),
                                             c.tileset.to_string()));
        });
        scene.world().each<terrain::TerrainComponent>([&](scene::Entity e, terrain::TerrainComponent& c) {
            const assets::AssetRecord* t = c.data.is_nil() ? nullptr : (*db)->find(c.data);
            if (!t || t->kind != assets::AssetKind::Terrain)
                errors.push_back(std::format("{}: entity '{}' uses missing terrain data {}", rel, entity_label(scene, e),
                                             c.data.to_string()));
            for (std::uint32_t i = 0; i < terrain::kMaxLayers; ++i)
                for (const bool normal : {false, true}) { // layer normal maps: ADR-1276
                    const Uuid& tex = normal ? c.layer_normal(i) : c.layer_texture(i);
                    if (tex.is_nil()) continue;
                    const assets::AssetRecord* x = (*db)->find(tex);
                    if (!x || x->kind != assets::AssetKind::Texture)
                        errors.push_back(std::format("{}: entity '{}' terrain layer {} uses missing {} {}", rel, entity_label(scene, e),
                                                     i, normal ? "normal map" : "texture", tex.to_string()));
                }
        });
        scene.world().each<audio::AudioSourceComponent>([&](scene::Entity e, audio::AudioSourceComponent& c) {
            if (!c.clip.empty() && !asset_paths.contains(c.clip))
                report.warnings.push_back(std::format("{}: entity '{}' uses missing audio clip '{}'", rel, entity_label(scene, e), c.clip));
        });
        // Baked lighting (ADR-0125): the scene's lightmap ships with it; a missing bake only
        // costs the baked lighting, so it is a warning.
        scene.world().each<gameplay::EnvironmentComponent>([&](scene::Entity e, gameplay::EnvironmentComponent& c) {
            if (c.lightmap.empty() || !packed_lightmaps.insert(c.lightmap).second) return;
            auto lpath = proj->resolve(c.lightmap);
            if (!lpath || !sfs::is_regular_file(*lpath, ec)) {
                report.warnings.push_back(std::format("{}: entity '{}' uses lightmap '{}', which is missing (bake lighting)", rel,
                                                      entity_label(scene, e), c.lightmap));
                return;
            }
            if (auto st = pw.add_file(c.lightmap, *lpath); !st) errors.push_back(std::format("{}: {}", c.lightmap, st.error().message));
        });
        // Streamed worlds (ADR-0090): the descriptor ships and every cell is checked like a scene.
        scene.world().each<world::WorldStreamingComponent>([&](scene::Entity e, world::WorldStreamingComponent& c) {
            if (c.world.empty() || !packed_worlds.insert(c.world).second) return;
            auto wpath = proj->resolve(c.world);
            if (!wpath) {
                errors.push_back(std::format("{}: entity '{}' streams world '{}': {}", rel, entity_label(scene, e), c.world,
                                             wpath.error().message));
                return;
            }
            auto desc = world::load_world_file(*wpath);
            if (!desc) {
                errors.push_back(std::format("{}: entity '{}' streams world '{}': {}", rel, entity_label(scene, e), c.world,
                                             desc.error().message));
                return;
            }
            if (auto st = pw.add_file(c.world, *wpath); !st) errors.push_back(std::format("{}: {}", c.world, st.error().message));
            for (const world::CellDesc& cell : desc->cells)
                for (const std::string* sc : {&cell.scene, &cell.hlod}) // HLOD proxies ship too (ADR-2452)
                    if (!sc->empty() && std::find(scenes.begin(), scenes.end(), *sc) == scenes.end()) scenes.push_back(*sc);
        });
        if (!rel.starts_with("assets/")) GAMUT_TRY_STATUS(pw.add_file(rel, *path));
    }
    if (!errors.empty()) {
        std::string msg = std::format("export failed with {} problem(s):", errors.size());
        for (const auto& e : errors) msg += "\n  " + e;
        return make_error(ErrorCode::InvalidArgument, msg);
    }

    // Last point a cancel is honoured: nothing has been written to the output folder yet.
    if (cancelled()) return cancel_error();
    stage(ExportStage::Writing);
    if (appimage) sfs::remove_all(app_dir, ec); // a fresh AppDir (moved here so a cancel deletes nothing)
    const fs::Path game_dir = res / std::string(kGameFolder);
    sfs::create_directories(game_dir, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot create {}: {}", game_dir.string(), ec.message()));
    report.pack = game_dir / std::string(kPackFile);
    pack::WriteOptions wo;
    wo.compress = o.compress;
    wo.level = o.compression_level;
    std::optional<pack::SigningKey> key;
    pack::OpenOptions verify;
    if (!o.signing_key.empty()) {
        auto loaded = pack::load_signing_key(o.signing_key);
        if (!loaded) return std::move(loaded).error();
        key = *loaded;
        wo.signing_key = &*key;
        verify.trusted_keys.push_back(key->public_key());
        report.signer = pack::to_hex(verify.trusted_keys.back());
    }
    pack::WriteStats ws;
    GAMUT_TRY_STATUS(pw.write(report.pack, wo, &ws));
    report.files = pw.size();
    report.payload_bytes = pw.payload_bytes();
    report.compressed_entries = ws.compressed_entries;
    report.textures_compressed = profile_stats.textures_compressed + profile_stats.textures_cached;
    report.pack_bytes = sfs::file_size(report.pack, ec);

    stage(ExportStage::Player);
    // Validate the archive we just wrote (and its signature) before declaring success.
    auto written = pack::Pack::open(report.pack, verify);
    if (!written) return std::move(written).error();
    for (const auto& e : (*written)->entries())
        if (auto bytes = (*written)->read(e.path); !bytes) return std::move(bytes).error();

    if (o.include_player && web) {
        // The web player (apps/web): gamut_web.html becomes index.html beside its script and module.
        const fs::Path& src = web_player;
        sfs::create_directories(out, ec);
        for (const auto& [from, to] : {std::pair{"gamut_web.html", "index.html"}, std::pair{"gamut_web.js", "gamut_web.js"},
                                       std::pair{"gamut_web.wasm", "gamut_web.wasm"}}) {
            sfs::copy_file(src / from, out / to, sfs::copy_options::overwrite_existing, ec);
            if (ec) return make_error(ErrorCode::IoError, std::format("cannot copy {}: {}", from, ec.message()));
        }
        report.executable = out / "index.html";
        if (auto html = fs::read_text(report.executable)) {
            std::string page = std::move(html).value();
            const std::string title = proj->settings().name.empty() ? std::string("Gamut game") : proj->settings().name;
            if (const auto at = page.find("<title>Gamut game</title>"); at != std::string::npos)
                page.replace(at, 25, "<title>" + html_escape(title) + "</title>");
            GAMUT_TRY_STATUS(fs::write_text_atomic(report.executable, page));
        }
    } else if (o.include_player) {
        const fs::Path src = o.player_executable.empty() ? default_player() : o.player_executable;
        if (!sfs::is_regular_file(src, ec)) return make_error(ErrorCode::NotFound, "player executable not found: " + src.string());
        const std::string name = target_os == "windows" && bundle_dir.empty() ? exe_base + ".exe" : exe_base;
        sfs::create_directories(exe_dir, ec);
        report.executable = exe_dir / name;
        sfs::copy_file(src, report.executable, sfs::copy_options::overwrite_existing, ec);
        if (ec) return make_error(ErrorCode::IoError, std::format("cannot copy player to {}: {}", report.executable.string(), ec.message()));
        sfs::permissions(report.executable, sfs::perms::owner_exec | sfs::perms::group_exec | sfs::perms::others_exec,
                         sfs::perm_options::add, ec);
        // The signer goes into the shipped player itself (ADR-2622), before any resource edits
        // and the code signing hooks.
        if (key) {
            if (auto slots = embed_pack_key(report.executable, key->public_key())) report.key_embedded = true;
            else
                report.warnings.push_back(std::format("the pack signer is only in export.json: {}", slots.error().message));
        }
    }
    // Precompiled shaders (ADR-1529), loose next to the pack so the player's cache reads them.
    stage(ExportStage::Shaders);
    if (o.bake_shaders && o.include_player && !web)
        report.baked_shaders = bake_shader_cache(**db, game_dir / std::string(kShaderCacheFolder), target_os);
    else sfs::remove_all(game_dir / std::string(kShaderCacheFolder), ec);
    stage(ExportStage::Finishing);
    // Native plugins (ADR-0078) ship as loose files next to the pack: shared libraries cannot be
    // loaded from inside an archive. Only plugins the player loads, with a library for this
    // platform, are copied.
    json::Value plugin_names = json::Value::array();
    {
        std::vector<plugin::DiscoveryIssue> issues;
        const auto manifests = plugin::discover(proj->root() / "plugins", &issues);
        for (const auto& i : issues) report.warnings.push_back(std::format("plugin {}: {}", i.path.string(), i.message));
        const fs::Path plugins_out = game_dir / "plugins";
        sfs::remove_all(plugins_out, ec);
        for (const auto& m : manifests) {
            if (!m.enabled || std::find(m.targets.begin(), m.targets.end(), "player") == m.targets.end()) continue;
            const auto lib = m.libraries.find(target_os); // the export's OS, not the host's (ADR-2623)
            if (lib == m.libraries.end() || !sfs::is_regular_file(m.dir / lib->second, ec)) {
                report.warnings.push_back(std::format("plugin '{}' has no built library for {}; not exported", m.name, target_os));
                continue;
            }
            const fs::Path dst = plugins_out / m.name;
            sfs::create_directories((dst / lib->second).parent_path(), ec);
            sfs::copy_file(m.manifest_path, dst / m.manifest_path.filename(), sfs::copy_options::overwrite_existing, ec);
            if (!ec) sfs::copy_file(m.dir / lib->second, dst / lib->second, sfs::copy_options::overwrite_existing, ec);
            if (ec) return make_error(ErrorCode::IoError, std::format("cannot export plugin '{}': {}", m.name, ec.message()));
            plugin_names.push(m.name);
            ++report.plugins;
        }
    }
    // The project's window.icon, decoded once for the bundle and executable icons.
    std::optional<render::Image> icon;
    if (const std::string& rel = proj->settings().window_icon; !rel.empty() && o.include_player) {
        if (auto img = render::load_image(proj->root() / rel)) icon = std::move(img).value();
        else report.warnings.push_back(std::format("window.icon {}: {}; the executable keeps the Gamut icon", rel, img.error().message));
    }
    // Explorer, shortcuts and the taskbar show the executable's icon resource (ADR-0438). The
    // resources are written with the Windows API, so a cross-export from another OS skips them.
    const bool windows_resources = target_os == "windows" && bundle_dir.empty() && o.include_player && !web;
#if !defined(_WIN32)
    if (windows_resources)
        report.warnings.push_back("the executable keeps the player's icon and version information: they can only be set when exporting on Windows (ADR-2623)");
#else
    if (icon && windows_resources) {
        auto ico = make_ico(*icon);
        Status st = ico ? set_windows_executable_icon(report.executable, *ico) : Status(std::move(ico).error());
        if (!st) report.warnings.push_back("cannot set the executable's icon: " + st.error().message);
    }
    // Explorer's Details tab and Task Manager read the version resource (ADR-1375).
    if (windows_resources && report.executable.extension() == ".exe") {
        WindowsVersionInfo vi;
        vi.product_name = proj->settings().name;
        vi.original_filename = report.executable.filename().string();
        vi.version = build::version();
        if (Status st = set_windows_executable_version(report.executable, make_windows_version_info(vi)); !st)
            report.warnings.push_back("cannot set the executable's version information: " + st.error().message);
    }
#endif
    if (!bundle_dir.empty()) {
        // Icon and Info.plist (ADR-0437): the project's window.icon, else the Gamut icon.
        if (!icon) {
            auto img = render::decode_image(default_icon_png());
            if (!img) return std::move(img).error();
            icon = std::move(img).value();
        }
        auto icns = make_icns(*icon);
        if (!icns) return std::move(icns).error();
        GAMUT_TRY_STATUS(fs::write_atomic(res / (exe_base + ".icns"), *icns));
        GAMUT_TRY_STATUS(fs::write_text_atomic(bundle_dir / "Contents" / "Info.plist",
                                                macos_info_plist(proj->settings().name, exe_base, bundle_identifier(proj->settings().name),
                                                                 exe_base + ".icns", build::version())));
        GAMUT_TRY_STATUS(fs::write_text_atomic(bundle_dir / "Contents" / "PkgInfo", "APPL????"));
    }
    GAMUT_TRY_STATUS(fs::write_text_atomic(res / "THIRD_PARTY_NOTICES.txt", third_party_notices()));
    // Asset Store installs keep their attributions in CREDITS.md (ADR-0174); CC BY content
    // must stay credited wherever the game ships, so the file travels with every export.
    if (const fs::Path credits = proj->root() / "CREDITS.md"; sfs::is_regular_file(credits)) {
        std::error_code copy_ec;
        sfs::copy_file(credits, res / "CREDITS.md", sfs::copy_options::overwrite_existing, copy_ec);
        if (copy_ec) return make_error(ErrorCode::IoError, std::format("cannot copy CREDITS.md: {}", copy_ec.message()));
    }

    json::Value files = json::Value::array();
    for (const auto& e : (*written)->entries()) {
        json::Value f = json::Value::object();
        f.set("path", e.path);
        f.set("bytes", static_cast<double>(e.size));
        f.set("stored_bytes", static_cast<double>(e.stored_size));
        f.set("codec", e.codec == pack::Codec::Zstd ? "zstd" : "stored");
        f.set("blake2b256", pack::to_hex(e.digest));
        files.push(std::move(f));
    }
    json::Value manifest = json::Value::object();
    manifest.set("gamut_export", 1);
    manifest.set("name", proj->settings().name);
    manifest.set("startup_scene", proj->settings().startup_scene);
    manifest.set("engine_version", build::version());
    manifest.set("engine_revision", build::git_revision());
    report.platform = std::format("{}-{}", target_os, target_arch);
    manifest.set("platform", report.platform);
    manifest.set("executable", report.executable.empty() ? std::string() : report.executable.filename().string());
    manifest.set("bundle", appimage ? exe_base + ".AppImage" : bundle_dir.empty() ? std::string() : bundle_dir.filename().string());
    manifest.set("pack", std::format("{}/{}", kGameFolder, kPackFile));
    manifest.set("pack_bytes", static_cast<double>(report.pack_bytes));
    manifest.set("pack_version", static_cast<double>(pack::kPackVersion));
    manifest.set("payload_bytes", static_cast<double>(report.payload_bytes));
    manifest.set("signing_public_key", report.signer);
    manifest.set("signing_key_embedded", report.key_embedded);
    manifest.set("target", report.target);
    manifest.set("cooked_bytes", static_cast<double>(report.cooked_bytes_in));
    manifest.set("cooked_bytes_shipped", static_cast<double>(report.cooked_bytes_out));
    if (report.texture_budget_bytes > 0) {
        manifest.set("texture_budget_bytes", static_cast<double>(report.texture_budget_bytes));
        manifest.set("over_texture_budget", report.over_texture_budget);
    }
    manifest.set("textures_mips_dropped", static_cast<double>(profile_stats.levels_dropped));
    manifest.set("textures_rgba8_stripped", static_cast<double>(profile_stats.rgba8_stripped));
    manifest.set("textures_compressed", static_cast<double>(profile_stats.textures_compressed + profile_stats.textures_cached));
    manifest.set("files", std::move(files));
    manifest.set("plugins", std::move(plugin_names));
    manifest.set("baked_shaders", static_cast<double>(report.baked_shaders));
    GAMUT_TRY_STATUS(fs::write_text_atomic(res / "export.json", json::stringify(manifest, true) + "\n"));
    if (appimage) {
        render::Image img;
        if (icon) img = *icon;
        else {
            auto def = render::decode_image(default_icon_png());
            if (!def) return std::move(def).error();
            img = std::move(def).value();
        }
        const fs::Path image = out / (exe_base + ".AppImage");
        GAMUT_TRY_STATUS(build_appimage(appimage_tool, app_dir, exe_base, proj->settings().name, img, image));
        sfs::remove_all(app_dir, ec);
        report.bundle = image;
        report.executable = image;
    }
    // Code signing, then notarisation (ADR-2622), over the finished export.
    if (!o.sign_command.empty() || !o.notarize_command.empty()) {
        HookPaths hp;
        hp.executable = report.executable;
        hp.path = report.bundle.empty() ? report.executable : report.bundle;
        hp.output = out;
        for (const auto& [label, command] : {std::pair<std::string_view, const std::vector<std::string>*>{"sign", &o.sign_command},
                                             {"notarize", &o.notarize_command}}) {
            if (command->empty()) continue;
            const auto args = expand_hook(*command, hp);
            report.hook_commands.push_back(format_command(args));
            if (!o.dry_run_hooks) GAMUT_TRY_STATUS(run_export_hook(label, args, out));
        }
    }
    GAMUT_LOG_INFO("export", "exported '{}' to {} ({} files, {} bytes)", proj->settings().name, out.string(), report.files,
                    report.pack_bytes);
    return report;
}

std::string resolve_export_bundle(std::string_view bundle, bool include_player, std::string_view platform) {
    if (bundle == "app" || bundle == "appimage" || bundle == "none") return std::string(bundle);
    if (!bundle.empty() && bundle != "auto") return {};
    return include_player && resolve_export_platform(platform) == "macos" ? "app" : "none";
}

Result<pack::OpenOptions> pack_open_options(const fs::Path& game_dir, std::string_view explicit_key) {
    pack::OpenOptions po;
    std::string expected(explicit_key);
    if (expected.empty()) {
        if (const auto embedded = embedded_pack_key()) {
            po.trusted_keys.push_back(*embedded); // ADR-2622: export.json cannot name another signer
            return po;
        }
        fs::Path dir = game_dir.lexically_normal();
        if (!dir.has_filename()) dir = dir.parent_path();
        const fs::Path manifest = dir.parent_path() / "export.json";
        std::error_code ec;
        if (std::filesystem::is_regular_file(manifest, ec)) {
            auto text = fs::read_text(manifest, 1u << 24);
            if (!text) return std::move(text).error();
            auto doc = json::parse(*text);
            if (!doc) return make_error(ErrorCode::ParseError, std::format("{}: {}", manifest.string(), doc.error().message));
            if (const auto* k = doc->find("signing_public_key"); k && k->is_string()) expected = k->as_string();
        }
    }
    if (!expected.empty()) {
        auto key = pack::public_key_from_hex(expected);
        if (!key) return make_error(ErrorCode::InvalidArgument, std::format("pack signer key: {}", key.error().message));
        po.trusted_keys.push_back(*key);
    }
    return po;
}

Result<pack::LayerStats> write_game_layer(const pack::Pack& base, const pack::Pack& target, pack::LayerKind kind,
                                          std::string_view name, const fs::Path& out, const pack::WriteOptions& options,
                                          const pack::Pack* after) {
    pack::LayerExtras extras;
    extras.after = after;
    if (kind == pack::LayerKind::Dlc) {
        constexpr std::string_view kIndex = ".gamut/assets.index.json";
        const auto load = [&](const pack::Pack& p) -> Result<json::Value> {
            auto bytes = p.read(kIndex, 64u << 20);
            if (!bytes) return make_error(ErrorCode::NotFound, std::format("{} is not an exported game (no asset index)", p.file_path().string()));
            return json::parse(std::string_view(reinterpret_cast<const char*>(bytes->data()), bytes->size()));
        };
        auto before = load(base);
        if (!before) return std::move(before).error();
        auto after_index = load(target);
        if (!after_index) return std::move(after_index).error();
        std::set<std::string> known;
        for (const json::Value& a : (*before)["assets"].as_array()) known.insert(a["uuid"].as_string_or(""));
        json::Value added = json::Value::array();
        for (const json::Value& a : (*after_index)["assets"].as_array())
            if (!known.contains(a["uuid"].as_string_or(""))) added.push(a);
        std::set<std::string> still;
        for (const json::Value& a : (*after_index)["assets"].as_array()) still.insert(a["uuid"].as_string_or(""));
        for (const std::string& u : known)
            if (!still.contains(u)) return make_error(ErrorCode::InvalidArgument, std::format("DLC cannot remove asset {} from the game; make a patch", u));
        json::Value doc = json::Value::object();
        doc.set("gamut_asset_index", 1);
        doc.set("assets", std::move(added));
        std::string file;
        for (const char c : name.empty() ? std::string_view("dlc") : name)
            file += std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' ? c : '_';
        extras.skip.emplace_back(kIndex);
        extras.add.emplace_back(std::format(".gamut/{}/{}.json", assets::AssetDatabase::kExtraIndexFolder, file), json::stringify(doc, false));
    }
    return pack::write_layer(base, target, kind, name, out, options, extras);
}

Result<std::vector<MountedLayer>> mount_game_layers(const fs::Path& game_dir, const pack::Pack& game,
                                                    const pack::OpenOptions& options) {
    return mount_game_layers(game_dir, std::shared_ptr<const pack::Pack>(std::shared_ptr<const pack::Pack>{}, &game), options);
}

Result<std::vector<MountedLayer>> mount_game_layers(const fs::Path& game_dir, std::shared_ptr<const pack::Pack> game,
                                                    const pack::OpenOptions& options) {
    std::vector<MountedLayer> out;
    const std::string game_id = pack::content_id(*game);
    struct Pending {
        MountedLayer layer;
        std::shared_ptr<pack::Pack> pack;
        std::string id;
    };
    std::vector<Pending> patches; // ADR-2516: mounted below in chain order
    const auto mount = [&](MountedLayer& m, std::shared_ptr<pack::Pack> pk) {
        // Changed entries may be deltas against the game pack (ADR-2507).
        pk->set_delta_base(game);
        fs::mount_layer(game_dir, std::move(pk), m.info.removed);
    };
    for (const std::string_view folder : {kDlcFolder, kPatchFolder}) {
        const fs::Path dir = game_dir / std::string(folder);
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) continue;
        std::vector<fs::Path> files;
        for (const auto& e : std::filesystem::directory_iterator(dir, ec))
            if (e.is_regular_file(ec) && e.path().extension() == ".vpak") files.push_back(e.path());
        std::sort(files.begin(), files.end());
        const pack::LayerKind want = folder == kDlcFolder ? pack::LayerKind::Dlc : pack::LayerKind::Patch;
        for (const fs::Path& f : files) {
            auto pk = pack::Pack::open(f, options);
            if (!pk) return make_error(pk.error().code, std::format("{}: {}", f.string(), pk.error().message));
            auto info = pack::read_layer(**pk);
            if (!info) return std::move(info).error();
            if (!*info)
                return make_error(ErrorCode::InvalidArgument, std::format("{} is not a patch or DLC pack (make one with `gamut pack patch` or `gamut pack dlc`)", f.string()));
            if ((*info)->kind != want)
                return make_error(ErrorCode::InvalidArgument, std::format("{} is a {} pack in the {} folder", f.string(),
                                                                          (*info)->kind == pack::LayerKind::Dlc ? "DLC" : "patch", folder));
            MountedLayer m{f, std::move(**info), false};
            if (m.info.kind == pack::LayerKind::Patch && m.info.base != game_id) {
                GAMUT_LOG_WARN("player", "skipping patch {}: it was made for a different game.vpak", f.filename().string());
                m.skipped = true;
            } else if (m.info.kind == pack::LayerKind::Patch) {
                std::string id = pack::content_id(**pk);
                patches.push_back({std::move(m), std::move(pk).value(), std::move(id)});
                continue;
            } else {
                mount(m, std::move(pk).value());
            }
            out.push_back(std::move(m));
        }
    }
    // Chain order: a patch mounts once its parent has (roots first, each pass in file-name order).
    std::set<std::string> mounted;
    std::vector<bool> done(patches.size(), false);
    for (bool progress = true; progress;) {
        progress = false;
        for (std::size_t i = 0; i < patches.size(); ++i) {
            Pending& p = patches[i];
            if (done[i] || !(p.layer.info.parent.empty() || mounted.contains(p.layer.info.parent))) continue;
            mount(p.layer, std::move(p.pack));
            mounted.insert(p.id);
            out.push_back(std::move(p.layer));
            done[i] = progress = true;
        }
    }
    for (std::size_t i = 0; i < patches.size(); ++i) {
        if (done[i]) continue;
        GAMUT_LOG_WARN("player", "skipping patch {}: it needs the patch it was made on top of, which is not installed",
                       patches[i].layer.file.filename().string());
        patches[i].layer.skipped = true;
        out.push_back(std::move(patches[i].layer));
    }
    return out;
}

} // namespace gamut::player
