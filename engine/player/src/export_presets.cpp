// SPDX-License-Identifier: Apache-2.0
// Export presets (ADR-0965); see export_presets.hpp.
#include "gamut/player/export_presets.hpp"

#include "gamut/core/json.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <set>

namespace gamut::player {

namespace {

constexpr std::array<std::string_view, 3> kTargets{"desktop", "web", "all"};
constexpr std::array<std::string_view, 4> kBundles{"auto", "app", "appimage", "none"};
constexpr int kPresetsVersion = 1;

fs::Path resolve(const fs::Path& root, const std::string& path) {
    if (path.empty()) return {};
    const fs::Path p(path);
    return (p.is_absolute() ? p : root / p).lexically_normal();
}

} // namespace

std::span<const std::string_view> export_preset_targets() noexcept { return kTargets; }

bool export_target_ships_player(std::string_view target) noexcept { return target == "desktop" || target == "web"; }

std::vector<std::string> validate_export_preset(const ExportPreset& p) {
    std::vector<std::string> problems;
    if (p.name.empty()) problems.emplace_back("the preset has no name");
    if (std::find(kTargets.begin(), kTargets.end(), p.target) == kTargets.end())
        problems.push_back(std::format("unknown target '{}' (desktop, web or all)", p.target));
    if (std::find(kBundles.begin(), kBundles.end(), p.bundle) == kBundles.end())
        problems.push_back(std::format("unknown packaging '{}' (auto, app, appimage or none)", p.bundle));
    if (p.platform != "auto" && resolve_export_platform(p.platform).empty())
        problems.push_back(std::format("unknown platform '{}' (auto, windows, macos or linux)", p.platform));
    if (p.output.empty()) problems.emplace_back("choose a folder for the export");
    if (p.compression_level < 1 || p.compression_level > 19) problems.emplace_back("compression level must be 1 to 19");
    return problems;
}

Result<std::vector<ExportPreset>> load_export_presets(const fs::Path& project_root) {
    const fs::Path file = project_root / kExportPresetsFile;
    std::error_code ec;
    if (!std::filesystem::exists(file, ec)) return std::vector<ExportPreset>{};
    auto text = fs::read_text(file);
    if (!text) return std::move(text).error();
    auto doc = json::parse(*text);
    if (!doc) return make_error(ErrorCode::ParseError, std::format("{}: {}", file.string(), doc.error().message));
    if (!doc->is_object() || !(*doc)["presets"].is_array())
        return make_error(ErrorCode::ParseError, std::format("{}: expected {{\"version\": 1, \"presets\": [...]}}", file.string()));
    if (const auto v = (*doc)["version"].as_int(kPresetsVersion); v > kPresetsVersion)
        return make_error(ErrorCode::Unsupported, std::format("{} is version {}; this Gamut reads version {}", file.string(), v, kPresetsVersion));
    std::vector<ExportPreset> out;
    for (const json::Value& e : (*doc)["presets"].as_array()) {
        if (!e.is_object()) continue;
        ExportPreset p;
        p.name = e["name"].as_string_or("");
        p.target = e["target"].as_string_or("desktop");
        p.output = e["output"].as_string_or("");
        p.executable_name = e["executable_name"].as_string_or("");
        p.pack_only = e["pack_only"].as_bool(false);
        p.bundle = e["bundle"].as_string_or("auto");
        p.platform = e["platform"].as_string_or("auto");
        p.compress = e["compress"].as_bool(true);
        p.compression_level = static_cast<int>(e["compression_level"].as_int(12));
        p.compress_textures = e["compress_textures"].as_bool(true);
        p.signing_key = e["signing_key"].as_string_or("");
        for (const auto& [field, hook] : {std::pair<const char*, std::vector<std::string>*>{"sign_command", &p.sign_command},
                                          {"notarize_command", &p.notarize_command}})
            for (const json::Value& arg : e[field].as_array())
                if (arg.is_string()) hook->push_back(arg.as_string());
        if (p.name.empty() || find_export_preset(out, p.name)) continue; // the first of a name wins
        out.push_back(std::move(p));
    }
    return out;
}

Status save_export_presets(const fs::Path& project_root, std::span<const ExportPreset> presets) {
    std::set<std::string> names;
    json::Value list = json::Value::array();
    for (const ExportPreset& p : presets) {
        if (p.name.empty()) return make_error(ErrorCode::InvalidArgument, "an export preset has no name");
        if (!names.insert(p.name).second) return make_error(ErrorCode::AlreadyExists, std::format("two export presets are named '{}'", p.name));
        json::Value e = json::Value::object();
        e.set("name", p.name);
        e.set("target", p.target);
        e.set("output", p.output);
        if (!p.executable_name.empty()) e.set("executable_name", p.executable_name);
        if (p.pack_only) e.set("pack_only", true);
        if (p.bundle != "auto") e.set("bundle", p.bundle);
        if (p.platform != "auto") e.set("platform", p.platform);
        if (!p.compress) e.set("compress", false);
        e.set("compression_level", static_cast<double>(p.compression_level));
        if (!p.compress_textures) e.set("compress_textures", false);
        if (!p.signing_key.empty()) e.set("signing_key", p.signing_key);
        for (const auto& [field, hook] : {std::pair<const char*, const std::vector<std::string>*>{"sign_command", &p.sign_command},
                                          {"notarize_command", &p.notarize_command}}) {
            if (hook->empty()) continue;
            json::Value args = json::Value::array();
            for (const auto& arg : *hook) args.push(arg);
            e.set(field, std::move(args));
        }
        list.push(std::move(e));
    }
    json::Value doc = json::Value::object();
    doc.set("version", static_cast<double>(kPresetsVersion));
    doc.set("presets", std::move(list));
    return fs::write_text_atomic(project_root / kExportPresetsFile, json::stringify(doc, true) + "\n");
}

const ExportPreset* find_export_preset(std::span<const ExportPreset> presets, std::string_view name) noexcept {
    for (const ExportPreset& p : presets)
        if (p.name == name) return &p;
    return nullptr;
}

Result<ExportOptions> export_options_for(const ExportPreset& preset, const fs::Path& project_root) {
    if (auto problems = validate_export_preset(preset); !problems.empty())
        return make_error(ErrorCode::InvalidArgument, std::format("export preset '{}': {}", preset.name, problems.front()));
    ExportOptions o;
    o.project = project_root;
    o.output = resolve(project_root, preset.output);
    o.executable_name = preset.executable_name;
    o.target = preset.target;
    o.include_player = export_target_ships_player(preset.target) && !preset.pack_only;
    o.bundle = preset.target == "desktop" ? preset.bundle : "none";
    o.platform = preset.target == "desktop" ? preset.platform : "auto";
    o.compress = preset.compress;
    o.compression_level = preset.compression_level;
    o.compress_textures = preset.compress_textures;
    o.signing_key = resolve(project_root, preset.signing_key);
    o.sign_command = preset.sign_command;
    o.notarize_command = preset.notarize_command;
    return o;
}

} // namespace gamut::player
