// SPDX-License-Identifier: Apache-2.0
#include "gamut/project/project.hpp"
#include "gamut/project/vcs.hpp"

#include "gamut/core/build_info.hpp"
#include "gamut/script/api.hpp"
#include "gamut/gameplay/gameplay.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <format>
#include <filesystem>
#include <system_error>

namespace gamut::project {

using json::Value;
namespace sfs = std::filesystem;

namespace {
Status bad(std::string message) { return make_error(ErrorCode::ParseError, std::move(message)); }

// How a layer is named in physics.ignore: its name, or its number when it has none.
std::string ignore_label(const std::string& name, int layer) { return name.empty() ? std::to_string(layer) : name; }

// Version 2 (ADR-2498): physics.collision_matrix, 16 strings of 16 '0'/'1', became physics.ignore,
// the list of layer pairs that do not collide, named as in physics.layers. The step runs on raw
// JSON (so `gamut migrate` keeps fields this build does not know) and keeps the old symmetric-AND
// rule: a pair switched off in either direction is ignored.
Status collision_matrix_to_ignore(Value& doc) {
    const Value* ph = doc.find("physics");
    if (!ph || !ph->is_object()) return {};
    const Value* rows = ph->find("collision_matrix");
    if (!rows) return {};
    if (!rows->is_array() || rows->size() != static_cast<std::size_t>(kPhysicsLayers))
        return bad("physics.collision_matrix must list 16 rows");
    std::array<std::uint32_t, kPhysicsLayers> masks{};
    for (int i = 0; i < kPhysicsLayers; ++i) {
        const Value& row = (*rows)[static_cast<std::size_t>(i)];
        const std::string bits = row.as_string_or("");
        if (!row.is_string() || bits.size() != static_cast<std::size_t>(kPhysicsLayers) || bits.find_first_not_of("01") != std::string::npos)
            return bad(std::format("physics.collision_matrix[{}] must be 16 characters of 0 and 1", i));
        for (int j = 0; j < kPhysicsLayers; ++j)
            if (bits[static_cast<std::size_t>(j)] == '1') masks[static_cast<std::size_t>(i)] |= 1u << j;
    }
    std::array<std::string, kPhysicsLayers> names{};
    if (const Value* layers = ph->find("layers"); layers && layers->is_array())
        for (std::size_t i = 0; i < layers->size() && i < names.size(); ++i) names[i] = (*layers)[i].as_string_or("");
    Value pairs = Value::array();
    for (int i = 0; i < kPhysicsLayers; ++i)
        for (int j = i; j < kPhysicsLayers; ++j) {
            const bool collide = ((masks[static_cast<std::size_t>(i)] >> j) & 1u) && ((masks[static_cast<std::size_t>(j)] >> i) & 1u);
            if (collide) continue;
            Value pair = Value::array();
            pair.push(Value(ignore_label(names[static_cast<std::size_t>(i)], i)));
            pair.push(Value(ignore_label(names[static_cast<std::size_t>(j)], j)));
            pairs.push(std::move(pair));
        }
    Value out = Value::object();
    for (const auto& [key, value] : ph->as_object()) {
        if (key == "collision_matrix") {
            if (pairs.size() > 0) out.set("ignore", pairs);
        } else {
            out.set(key, value);
        }
    }
    doc.set("physics", std::move(out));
    return {};
}
} // namespace

const migration::Format& project_format() {
    static const migration::Format format(
        "gamut.project", kProjectFormatVersion,
        {migration::Step{1, "version 2: physics.collision_matrix becomes physics.ignore, a list of named layer pairs", collision_matrix_to_ignore}});
    return format;
}

namespace {

Value settings_to_json(const ProjectSettings& s) {
    Value v = s.extra.is_object() ? s.extra : Value::object();
    v.set("format", "gamut.project");
    v.set("version", kProjectFormatVersion);
    v.set("name", s.name);
    v.set("startup_scene", s.startup_scene);
    v.set("template", s.template_id);
    v.set("engine_version", s.engine_version);
    Value window = Value::object();
    window.set("width", s.window_width);
    window.set("height", s.window_height);
    window.set("vsync", s.vsync);
    if (!s.window_icon.empty()) window.set("icon", s.window_icon);
    v.set("window", std::move(window));
    Value rendering = Value::object();
    rendering.set("quality", s.render_quality);
    if (s.render_scale > 0.0f) rendering.set("render_scale", s.render_scale);
    if (s.target_fps > 0) {
        rendering.set("target_fps", s.target_fps);
        rendering.set("dynamic_resolution_min", s.dynamic_resolution_min);
    }
    if (!s.temporal_upscale) rendering.set("temporal_upscale", false);
    if (s.mobile_quality != "auto") rendering.set("mobile_quality", s.mobile_quality);
    if (s.mobile_target_fps != 30) rendering.set("mobile_target_fps", s.mobile_target_fps);
    if (s.background_fps != 30) rendering.set("background_fps", s.background_fps);
    if (s.asset_budget_mb >= 0) rendering.set("asset_budget_mb", s.asset_budget_mb);
    if (s.texture_budget_mb > 0.0) rendering.set("texture_budget_mb", s.texture_budget_mb);
    if (s.texture_streaming) rendering.set("texture_streaming", true);
    if (s.preview_textures != "off") rendering.set("preview_textures", s.preview_textures);
    v.set("rendering", std::move(rendering));
    v.set("input", s.input.to_json());
    if (s.save_version != 1) v.set("save_version", s.save_version);
    if (s.default_locale != "en") v.set("default_locale", s.default_locale);
    if (s.developer_console != "development") v.set("developer_console", s.developer_console);
    v.set("script_api", script::to_string(s.script_api));
    // "physics" only when something differs from the defaults, so old projects stay unchanged.
    bool named = false, matrix = false;
    for (int i = 0; i < kPhysicsLayers; ++i) {
        named = named || s.physics_layer_names[i] != (i == 0 ? "Default" : "");
        matrix = matrix || (s.physics_layer_matrix[i] & kAllPhysicsLayers) != kAllPhysicsLayers;
    }
    if (named || matrix) {
        Value physics = Value::object();
        if (named) {
            Value names = Value::array();
            for (const auto& n : s.physics_layer_names) names.push(Value(n));
            physics.set("layers", std::move(names));
        }
        if (matrix) {
            // The pairs that do not collide, by layer name (ADR-2498): short and readable in reviews.
            Value pairs = Value::array();
            for (int i = 0; i < kPhysicsLayers; ++i)
                for (int j = i; j < kPhysicsLayers; ++j) {
                    if (physics_layers_collide(s, i, j)) continue;
                    Value pair = Value::array();
                    pair.push(Value(ignore_label(s.physics_layer_names[static_cast<std::size_t>(i)], i)));
                    pair.push(Value(ignore_label(s.physics_layer_names[static_cast<std::size_t>(j)], j)));
                    pairs.push(std::move(pair));
                }
            physics.set("ignore", std::move(pairs));
        }
        v.set("physics", std::move(physics));
    }
    // "network" only when something differs from the defaults (ADR-0506).
    if (s.network != ProjectSettings::Network{}) {
        Value net = Value::object();
        net.set("snapshot_rate", s.network.snapshot_rate);
        net.set("snapshot_budget", s.network.snapshot_budget);
        net.set("client_bandwidth_kbps", s.network.client_bandwidth_kbps);
        net.set("priority_distance", s.network.priority_distance);
        v.set("network", std::move(net));
    }
    return v;
}

} // namespace

int physics_layer_index(const ProjectSettings& s, std::string_view name) noexcept {
    if (name.empty()) return -1;
    for (int i = 0; i < kPhysicsLayers; ++i)
        if (s.physics_layer_names[static_cast<std::size_t>(i)] == name) return i;
    int n = 0;
    for (char c : name) {
        if (c < '0' || c > '9' || n > kPhysicsLayers) return -1;
        n = n * 10 + (c - '0');
    }
    return n < kPhysicsLayers ? n : -1;
}

std::string physics_layer_label(const ProjectSettings& s, int layer) {
    if (layer < 0 || layer >= kPhysicsLayers) return std::to_string(layer);
    const std::string& n = s.physics_layer_names[static_cast<std::size_t>(layer)];
    return n.empty() ? std::to_string(layer) : std::format("{} {}", layer, n);
}

bool physics_layers_collide(const ProjectSettings& s, int a, int b) noexcept {
    if (a < 0 || b < 0 || a >= kPhysicsLayers || b >= kPhysicsLayers) return false;
    return (s.physics_layer_matrix[static_cast<std::size_t>(a)] >> b) & 1u;
}

void set_physics_layers_collide(ProjectSettings& s, int a, int b, bool collide) noexcept {
    if (a < 0 || b < 0 || a >= kPhysicsLayers || b >= kPhysicsLayers) return;
    auto& ra = s.physics_layer_matrix[static_cast<std::size_t>(a)];
    auto& rb = s.physics_layer_matrix[static_cast<std::size_t>(b)];
    if (collide) {
        ra |= 1u << b;
        rb |= 1u << a;
    } else {
        ra &= ~(1u << b);
        rb &= ~(1u << a);
    }
}

Status validate_physics_layer_name(const ProjectSettings& s, int layer, std::string_view name) {
    if (layer < 0 || layer >= kPhysicsLayers) return make_error(ErrorCode::InvalidArgument, "layer must be 0 to 15");
    if (name.empty()) return {};
    if (name.size() > 32) return make_error(ErrorCode::InvalidArgument, "layer names are at most 32 characters");
    bool digits_only = true;
    for (char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (!(std::isalnum(u) || c == ' ' || c == '_' || c == '-'))
            return make_error(ErrorCode::InvalidArgument, "layer names use letters, digits, spaces, '_' and '-'");
        digits_only = digits_only && std::isdigit(u);
    }
    if (digits_only) return make_error(ErrorCode::InvalidArgument, "a layer name cannot be only a number");
    if (name.front() == ' ' || name.back() == ' ')
        return make_error(ErrorCode::InvalidArgument, "layer names cannot start or end with a space");
    for (int i = 0; i < kPhysicsLayers; ++i)
        if (i != layer && s.physics_layer_names[static_cast<std::size_t>(i)] == name)
            return make_error(ErrorCode::AlreadyExists, std::format("layer {} is already called {}", i, name));
    return {};
}

namespace {

Status settings_from_json(const Value& source, ProjectSettings& s) {
    if (source["format"].as_string_or("") != "gamut.project") return bad("not a gamut.project file");
    Value v = source;
    if (auto report = project_format().upgrade(v); !report) return std::move(report).error();
    s.name = v["name"].as_string_or("Untitled");
    s.startup_scene = v["startup_scene"].as_string_or("scenes/main.vscene");
    s.template_id = v["template"].as_string_or("");
    s.engine_version = v["engine_version"].as_string_or("");
    const Value& w = v["window"];
    s.window_width = static_cast<int>(std::clamp<std::int64_t>(w["width"].as_int(1280), 64, 16384));
    s.window_height = static_cast<int>(std::clamp<std::int64_t>(w["height"].as_int(720), 64, 16384));
    s.vsync = w["vsync"].as_bool(true);
    s.window_icon = w["icon"].as_string_or("");
    const Value& r = v["rendering"];
    s.render_quality = r["quality"].as_string_or("auto");
    if (s.render_quality != "low" && s.render_quality != "medium" && s.render_quality != "high" &&
        s.render_quality != "ultra" && s.render_quality != "auto")
        return bad("rendering.quality must be low, medium, high, ultra or auto");
    s.mobile_quality = r["mobile_quality"].as_string_or("auto");
    if (s.mobile_quality != "low" && s.mobile_quality != "medium" && s.mobile_quality != "high" &&
        s.mobile_quality != "ultra" && s.mobile_quality != "auto")
        return bad("rendering.mobile_quality must be low, medium, high, ultra or auto");
    const auto mfps = r["mobile_target_fps"].as_int(30);
    if (mfps < 0 || mfps > 1000) return bad("rendering.mobile_target_fps must be 0 (off) or between 1 and 1000");
    s.mobile_target_fps = static_cast<int>(mfps);
    const auto bfps = r["background_fps"].as_int(30);
    if (bfps < 0 || bfps > 1000) return bad("rendering.background_fps must be 0 (off) or between 1 and 1000");
    s.background_fps = static_cast<int>(bfps);
    const auto budget = r["asset_budget_mb"].as_int(-1);
    if (budget < -1 || budget > 1048576)
        return bad("rendering.asset_budget_mb must be -1 (auto), 0 (unlimited) or between 1 and 1048576");
    s.asset_budget_mb = static_cast<int>(budget);
    if (const json::Value* tb = r.find("texture_budget_mb")) {
        const double mb = tb->as_number(-1.0);
        if (!tb->is_number() || !(mb >= 0.0 && mb <= 1048576.0))
            return bad("rendering.texture_budget_mb must be 0 (no budget) or a number of megabytes up to 1048576");
        s.texture_budget_mb = mb;
    }
    s.texture_streaming = r["texture_streaming"].as_bool(false);
    s.preview_textures = r["preview_textures"].as_string_or("off");
    if (s.preview_textures != "off" && s.preview_textures != "desktop")
        return bad("rendering.preview_textures must be \"off\" or \"desktop\"");
    s.render_scale = r["render_scale"].as_float(0.0f);
    if (!(s.render_scale == 0.0f || (s.render_scale >= 0.25f && s.render_scale <= 2.0f)))
        return bad("rendering.render_scale must be 0 (tier default) or between 0.25 and 2");
    const auto fps = r["target_fps"].as_int(0);
    if (fps < 0 || fps > 1000) return bad("rendering.target_fps must be 0 (off) or between 1 and 1000");
    s.target_fps = static_cast<int>(fps);
    s.temporal_upscale = r["temporal_upscale"].as_bool(true);
    s.dynamic_resolution_min = r["dynamic_resolution_min"].as_float(0.5f);
    if (!(s.dynamic_resolution_min >= 0.25f && s.dynamic_resolution_min <= 1.0f))
        return bad("rendering.dynamic_resolution_min must be between 0.25 and 1");
    if (const Value* in = v.find("input")) {
        auto map = gameplay::InputMap::from_json(*in);
        if (!map) return bad(map.error().message);
        s.input = std::move(*map);
    } else {
        s.input = gameplay::default_input_map();
    }
    const auto save_version = v["save_version"].as_int(1);
    if (save_version < 1 || save_version > 1000000) return bad("save_version must be between 1 and 1000000");
    s.save_version = static_cast<std::uint32_t>(save_version);
    s.default_locale = v["default_locale"].as_string_or("en");
    if (s.default_locale.empty() || s.default_locale.size() > 32 ||
        !std::ranges::all_of(s.default_locale, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; }))
        return bad("default_locale must be a locale code such as \"en\" or \"pt-BR\"");
    s.developer_console = v["developer_console"].as_string_or("development");
    if (s.developer_console != "off" && s.developer_console != "development" && s.developer_console != "always")
        return bad("developer_console must be \"off\", \"development\" or \"always\"");
    if (const Value* api = v.find("script_api")) {
        if (!api->is_string()) return bad("script_api must be a version string such as \"1.0\"");
        auto parsed = script::parse_api_version(api->as_string());
        if (!parsed) return bad(parsed.error().message);
        s.script_api = *parsed;
    } else {
        s.script_api = {1, 0}; // written before the script API was versioned
    }
    s.physics_layer_names = {};
    s.physics_layer_names[0] = "Default";
    s.physics_layer_matrix.fill(kAllPhysicsLayers);
    if (const Value* ph = v.find("physics")) {
        if (!ph->is_object()) return bad("physics must be an object");
        if (const Value* names = ph->find("layers")) {
            if (!names->is_array() || names->size() > static_cast<std::size_t>(kPhysicsLayers))
                return bad("physics.layers must be a list of at most 16 layer names");
            s.physics_layer_names = {};
            for (std::size_t i = 0; i < names->size(); ++i) {
                const Value& n = (*names)[i];
                if (!n.is_string()) return bad("physics.layers entries must be strings");
                if (auto st = validate_physics_layer_name(s, static_cast<int>(i), n.as_string()); !st)
                    return bad(std::format("physics.layers[{}]: {}", i, st.error().message));
                s.physics_layer_names[i] = n.as_string();
            }
        }
        if (ph->find("collision_matrix"))
            return bad("physics.collision_matrix was replaced by physics.ignore in project version 2; run gamut migrate");
        if (const Value* ignore = ph->find("ignore")) {
            if (!ignore->is_array() || ignore->size() > static_cast<std::size_t>(kPhysicsLayers * (kPhysicsLayers + 1) / 2))
                return bad("physics.ignore must be a list of [layer, layer] pairs");
            for (std::size_t k = 0; k < ignore->size(); ++k) {
                const Value& pair = (*ignore)[k];
                if (!pair.is_array() || pair.size() != 2) return bad(std::format("physics.ignore[{}] must be a pair of layers such as [\"Player\", \"Debris\"]", k));
                int layer[2] = {-1, -1};
                for (std::size_t e = 0; e < 2; ++e) {
                    const Value& item = pair[e];
                    if (item.is_string()) {
                        layer[e] = physics_layer_index(s, item.as_string());
                    } else if (item.is_number() && static_cast<double>(item.as_int(-1)) == item.as_number()) {
                        const auto n = item.as_int(-1);
                        layer[e] = n >= 0 && n < kPhysicsLayers ? static_cast<int>(n) : -1;
                    }
                    if (layer[e] < 0) return bad(std::format("physics.ignore[{}][{}] is not a layer name or a number from 0 to 15", k, e));
                }
                set_physics_layers_collide(s, layer[0], layer[1], false);
            }
        }
    }
    s.network = {};
    if (const Value* nw = v.find("network")) {
        if (!nw->is_object()) return bad("network must be an object");
        const ProjectSettings::Network d;
        s.network.snapshot_rate = (*nw)["snapshot_rate"].as_float(d.snapshot_rate);
        if (!(s.network.snapshot_rate >= 1.0f && s.network.snapshot_rate <= 120.0f))
            return bad("network.snapshot_rate must be between 1 and 120 snapshots per second");
        const auto snap_budget = (*nw)["snapshot_budget"].as_int(d.snapshot_budget);
        if (snap_budget < 200 || snap_budget > 60000) return bad("network.snapshot_budget must be between 200 and 60000 bytes");
        s.network.snapshot_budget = static_cast<int>(snap_budget);
        s.network.client_bandwidth_kbps = (*nw)["client_bandwidth_kbps"].as_float(d.client_bandwidth_kbps);
        if (!(s.network.client_bandwidth_kbps == 0.0f || (s.network.client_bandwidth_kbps >= 8.0f && s.network.client_bandwidth_kbps <= 100000.0f)))
            return bad("network.client_bandwidth_kbps must be 0 (unlimited) or between 8 and 100000");
        s.network.priority_distance = (*nw)["priority_distance"].as_float(d.priority_distance);
        if (!(s.network.priority_distance >= 0.0f && s.network.priority_distance <= 100000.0f))
            return bad("network.priority_distance must be between 0 (off) and 100000 metres");
    }
    s.extra = Value::object();
    for (const auto& [key, value] : v.as_object()) {
        if (key == "format" || key == "version" || key == "name" || key == "startup_scene" || key == "template" ||
            key == "engine_version" || key == "window" || key == "rendering" || key == "input" ||
            key == "save_version" || key == "default_locale" || key == "developer_console" || key == "script_api" || key == "physics" ||
            key == "network")
            continue;
        s.extra.set(key, value);
    }
    if (!fs::sanitize_relative(s.startup_scene)) return bad("startup_scene must be a project-relative path");
    return {};
}

fs::Path path_from_utf8(std::string_view s) {
    std::u8string u;
    u.reserve(s.size());
    for (const char c : s) u.push_back(static_cast<char8_t>(c));
    return fs::Path(u);
}

std::string path_to_utf8(const fs::Path& p) {
    const std::u8string u = p.u8string();
    std::string out;
    out.reserve(u.size());
    for (const char8_t c : u) out.push_back(static_cast<char>(c));
    return out;
}

constexpr std::string_view kGitIgnore =
    "# GAMUT: derived data, safe to delete\n/.gamut/\n/build/\n# previous save generations and damaged copies\n.*.vbak*\n.*.damaged\n.*.tmp*\n";

// VS Code with luau-lsp (ADR-0434): the engine API as a definition file, the settings that load it
// and the extension recommendation. Existing settings files are left alone.
constexpr std::string_view kVsCodeSettings = R"({
    "luau-lsp.types.definitionFiles": ["gamut.d.luau"],
    "luau-lsp.types.roblox": false,
    "luau-lsp.platform.type": "standard",
    "luau-lsp.sourcemap.enabled": false,
    "files.associations": { "*.luau": "luau" }
}
)";
constexpr std::string_view kVsCodeExtensions = R"({
    "recommendations": ["JohnnyMorganz.luau-lsp"]
}
)";

std::string readme(std::string_view name, std::string_view template_name) {
    return std::string("# ") + std::string(name) +
           "\n\nCreated with Gamut from the " + std::string(template_name) +
           " template.\n\n- `gamut.project` - project settings\n- `assets/` - source assets (each with a `.meta` file; "
           "commit both)\n- `assets/scripts/` - Luau gameplay scripts, hot reloaded while playing in the editor\n"
           "- `scenes/` - scenes (`.vscene`, JSON)\n- `.gamut/` - import cache and development save games, safe to delete\n\n"
           "Open the folder in the Gamut editor, or run `gamut run <this folder>`.\n";
}
} // namespace

bool Project::is_project_dir(const fs::Path& directory) {
    return fs::exists(directory / kProjectFileName);
}

Result<Project> Project::create(const fs::Path& directory, std::string_view name, std::string_view template_id,
                                const TemplateOptions& options) {
    const auto& list = templates();
    const auto it = std::find_if(list.begin(), list.end(), [&](const TemplateInfo& t) { return t.id == template_id; });
    if (it == list.end()) return make_error(ErrorCode::InvalidArgument, "unknown template '" + std::string(template_id) + "'");
    if (options.character != kNoCharacter && !find_starter_character(options.character))
        return make_error(ErrorCode::InvalidArgument, "unknown starter character '" + options.character + "' (mannequin_m or none)");
    if (name.empty()) return make_error(ErrorCode::InvalidArgument, "project name must not be empty");
    std::error_code ec;
    if (sfs::exists(directory, ec)) {
        if (!sfs::is_directory(directory, ec) || !sfs::is_empty(directory, ec))
            return make_error(ErrorCode::AlreadyExists, "target folder exists and is not empty: " + directory.string());
    }
    sfs::create_directories(directory / "assets", ec);
    if (!ec) sfs::create_directories(directory / "scenes", ec);
    if (ec) return make_error(ErrorCode::IoError, "cannot create project folders: " + ec.message());

    Project p;
    p.root_ = sfs::absolute(directory, ec).lexically_normal();
    p.settings_.name = std::string(name);
    p.settings_.template_id = std::string(template_id);
    p.settings_.engine_version = build::version();

    register_components();
    scene::Scene starter;
    GAMUT_TRY_STATUS(build_template_scene(template_id, starter, options));
    for (const TemplateFile& f : template_files(template_id, options)) {
        auto path = p.resolve(f.path);
        if (!path) return std::move(path).error();
        sfs::create_directories(path->parent_path(), ec);
        if (ec) return make_error(ErrorCode::IoError, "cannot create " + path->parent_path().string() + ": " + ec.message());
        GAMUT_TRY_STATUS(fs::write_text_atomic(*path, f.content));
    }
    starter.name = "Main";
    auto scene_path = p.resolve(p.settings_.startup_scene);
    if (!scene_path) return std::move(scene_path).error();
    GAMUT_TRY_STATUS(starter.save_file(*scene_path));
    GAMUT_TRY_STATUS(fs::write_text_atomic(p.root_ / ".gitignore", kGitIgnore));
    if (auto attributes = ensure_gitattributes(p.root_); !attributes) return std::move(attributes).error(); // ADR-0578
    GAMUT_TRY_STATUS(fs::write_text_atomic(p.root_ / "README.md", readme(name, it->display_name)));
    GAMUT_TRY_STATUS(write_script_editor_support(p.root_));
    GAMUT_TRY_STATUS(p.save());
    return p;
}

Status write_script_editor_support(const fs::Path& root) {
    auto api = script::describe_api();
    if (!api) return std::move(api).error();
    auto defs = script::luau_definitions(*api);
    if (!defs) return std::move(defs).error();
    GAMUT_TRY_STATUS(fs::write_text_atomic(root / std::string(kLuauDefinitionsFile), *defs));
    std::error_code ec;
    sfs::create_directories(root / ".vscode", ec);
    if (ec) return make_error(ErrorCode::IoError, "cannot create .vscode: " + ec.message());
    if (!sfs::exists(root / ".vscode" / "settings.json", ec))
        GAMUT_TRY_STATUS(fs::write_text_atomic(root / ".vscode" / "settings.json", kVsCodeSettings));
    if (!sfs::exists(root / ".vscode" / "extensions.json", ec))
        GAMUT_TRY_STATUS(fs::write_text_atomic(root / ".vscode" / "extensions.json", kVsCodeExtensions));
    return {};
}

Result<Project> Project::open(const fs::Path& path) {
    std::error_code ec;
    fs::Path root = path;
    if (path.filename() == kProjectFileName && fs::exists(path)) root = path.parent_path();
    if (!is_project_dir(root)) return make_error(ErrorCode::NotFound, "no gamut.project in " + root.string());
    auto text = fs::read_with_recovery(root / kProjectFileName, json::document_validator("gamut.project"),
                                       fs::kDefaultHistory, 1u << 20);
    if (!text) return std::move(text).error();
    auto doc = json::parse(text->bytes);
    if (!doc) return make_error(ErrorCode::ParseError, "gamut.project: " + doc.error().message);
    Project p;
    p.root_ = sfs::absolute(root, ec).lexically_normal();
    GAMUT_TRY_STATUS(settings_from_json(*doc, p.settings_));
    return p;
}

Status Project::save() const {
    return fs::write_safely(file(), json::stringify(settings_to_json(settings_)) + "\n",
                            {.validate = json::document_validator("gamut.project")});
}

Result<fs::Path> Project::resolve(std::string_view rel) const { return fs::resolve_under(root_, rel); }

std::string Project::relative(const fs::Path& path) const {
    std::error_code ec;
    const fs::Path abs = sfs::absolute(path, ec).lexically_normal();
    const fs::Path rel = abs.lexically_relative(root_);
    if (rel.empty()) return {};
    const std::string s = rel.generic_string();
    if (s == ".." || s.starts_with("../")) return {};
    return s;
}

std::vector<std::string> Project::scenes() const {
    std::vector<std::string> out;
    const fs::Path dir = scenes_dir();
    for (const std::string& rel : fs::list_files(dir))
        if (fs::Path(rel).extension() == kSceneExtension) out.push_back(relative(dir / fs::Path(rel)));
    std::sort(out.begin(), out.end());
    return out;
}

// ---- recent projects ---------------------------------------------------------------------------

fs::Path RecentProjects::default_file() { return fs::user_data_dir() / "recent_projects.json"; }

RecentProjects::RecentProjects(fs::Path file) : file_(std::move(file)) {
    auto text = fs::read_text(file_, 1u << 20);
    if (!text) return;
    auto doc = json::parse(*text);
    if (!doc || !(*doc)["projects"].is_array()) return;
    const Value& arr = (*doc)["projects"];
    for (std::size_t i = 0; i < arr.size() && entries_.size() < kMax; ++i) {
        if (arr[i].is_string()) entries_.push_back(path_from_utf8(arr[i].as_string_or("")));
    }
}

void RecentProjects::add(const fs::Path& root) {
    remove(root);
    entries_.insert(entries_.begin(), root);
    if (entries_.size() > kMax) entries_.resize(kMax);
}

void RecentProjects::remove(const fs::Path& root) {
    std::erase_if(entries_, [&](const fs::Path& p) { return p.lexically_normal() == root.lexically_normal(); });
}

Status RecentProjects::save() const {
    std::error_code ec;
    sfs::create_directories(file_.parent_path(), ec);
    Value doc = Value::object();
    Value arr = Value::array();
    for (const auto& p : entries_) {
        arr.push(path_to_utf8(p));
    }
    doc.set("projects", std::move(arr));
    return fs::write_text_atomic(file_, json::stringify(doc) + "\n");
}

Result<std::string> expand_bridge_variables(std::string_view text, const fs::Path& project_root,
                                            const fs::Path& save_directory) {
    std::string out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t open = text.find("${", pos);
        if (open == std::string_view::npos) {
            out.append(text.substr(pos));
            break;
        }
        out.append(text.substr(pos, open - pos));
        const std::size_t close = text.find('}', open);
        if (close == std::string_view::npos) return make_error(ErrorCode::ParseError, std::format("unclosed '${{' in '{}'", text));
        const std::string_view var = text.substr(open + 2, close - open - 2);
        if (var == "project") out += project_root.generic_string();
        else if (var == "saves") out += save_directory.generic_string();
        else if (var.starts_with("env:")) {
            std::string_view env = var.substr(4), fallback;
            bool has_fallback = false;
            if (const std::size_t d = env.find(":-"); d != std::string_view::npos) {
                fallback = env.substr(d + 2);
                env = env.substr(0, d);
                has_fallback = true;
            }
            const char* value = std::getenv(std::string(env).c_str());
            if (value && *value) out += value;
            else if (has_fallback) out += fallback;
            else return make_error(ErrorCode::NotFound, std::format("environment variable {} is not set", env));
        } else {
            return make_error(ErrorCode::InvalidArgument, std::format("unknown variable '${{{}}}' (project, saves, env:NAME)", var));
        }
        pos = close + 1;
    }
    return out;
}

Result<process::LaunchOptions> bridge_launch(const Project& project, std::string_view name, const fs::Path& save_directory) {
    const Value* bridges = project.settings().extra.find("bridges");
    const Value* entry = bridges && bridges->is_object() ? bridges->find(name) : nullptr;
    if (!entry || !entry->is_object())
        return make_error(ErrorCode::NotFound, std::format("the project has no bridge named '{}' (\"bridges\" in gamut.project)", name));
    const Value* command = entry->find("command");
    if (!command || !command->is_array() || command->as_array().empty())
        return make_error(ErrorCode::InvalidArgument, std::format("bridge '{}': \"command\" must be a non-empty array of strings", name));
    process::LaunchOptions o;
    for (const Value& part : command->as_array()) {
        if (!part.is_string()) return make_error(ErrorCode::InvalidArgument, std::format("bridge '{}': command parts must be strings", name));
        auto expanded = expand_bridge_variables(part.as_string(), project.root(), save_directory);
        if (!expanded) return make_error(expanded.error().code, std::format("bridge '{}': {}", name, expanded.error().message));
        o.args.push_back(std::move(*expanded));
    }
    // Relative program paths with a directory are project-relative; bare names use PATH.
    if (fs::Path program(o.args.front()); program.is_relative() && o.args.front().find('/') != std::string::npos)
        o.args.front() = (project.root() / program).lexically_normal().string();
    o.working_directory = project.root().string();
    if (const Value* wd = entry->find("working_directory"); wd && wd->is_string()) {
        auto expanded = expand_bridge_variables(wd->as_string(), project.root(), save_directory);
        if (!expanded) return make_error(expanded.error().code, std::format("bridge '{}': {}", name, expanded.error().message));
        fs::Path dir(*expanded);
        o.working_directory = (dir.is_relative() ? project.root() / dir : dir).lexically_normal().string();
    }
    if (const Value* d = entry->find("discard_stderr"); d && d->is_bool()) o.discard_stderr = d->as_bool();
    std::error_code ec;
    if (!save_directory.empty()) std::filesystem::create_directories(save_directory, ec);
    return o;
}

} // namespace gamut::project
