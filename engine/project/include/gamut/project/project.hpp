// SPDX-License-Identifier: Apache-2.0
// Gamut projects: a folder owned by the developer containing `gamut.project`, `assets/`,
// `scenes/` and a disposable `.gamut/` cache. Shared by the editor, CLI and player.
#pragma once
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/core/migration.hpp"
#include "gamut/core/process.hpp"
#include "gamut/gameplay/input_map.hpp"
#include "gamut/project/characters.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/script/api.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::project {

inline constexpr std::string_view kProjectFileName = "gamut.project";
inline constexpr int kProjectFormatVersion = 2;
// The versioned gamut.project format and its migration chain (ADR-0100).
[[nodiscard]] const migration::Format& project_format();
inline constexpr std::string_view kSceneExtension = ".vscene";

// Script editing outside the Studio (ADR-0434): writes `gamut.d.luau` (the engine's Luau API for
// luau-lsp and luau-analyze) into the project root, plus `.vscode/settings.json` loading it and
// `.vscode/extensions.json` recommending luau-lsp when those files do not exist yet. New projects
// get them; `gamut script-api --luau-defs <project>` refreshes an existing one.
inline constexpr std::string_view kLuauDefinitionsFile = "gamut.d.luau";
[[nodiscard]] Status write_script_editor_support(const fs::Path& project_root);

// Collision layers (ADR-0505); the same numbers as physics::kMaxLayers / kAllLayers.
inline constexpr int kPhysicsLayers = 16;
inline constexpr std::uint32_t kAllPhysicsLayers = 0xFFFFu;

struct ProjectSettings;
// Index of the layer named `name` (case-sensitive), or of a number "0".."15"; -1 when none.
[[nodiscard]] int physics_layer_index(const ProjectSettings& s, std::string_view name) noexcept;
// "3 Enemies", or "3" when the layer has no name.
[[nodiscard]] std::string physics_layer_label(const ProjectSettings& s, int layer);
[[nodiscard]] bool physics_layers_collide(const ProjectSettings& s, int a, int b) noexcept;
// Sets both directions (the matrix stays symmetric). Out-of-range layers are ignored.
void set_physics_layers_collide(ProjectSettings& s, int a, int b, bool collide) noexcept;
// Checks a layer name: up to 32 characters, letters, digits, spaces, '_' or '-', not only a
// number, not already used by another layer. Empty clears the name. Returns the reason.
[[nodiscard]] Status validate_physics_layer_name(const ProjectSettings& s, int layer, std::string_view name);

struct ProjectSettings {
    std::string name{"Untitled"};
    std::string startup_scene{"scenes/main.vscene"}; // project-relative
    std::string template_id;
    std::string engine_version;   // engine version that created/last saved the project
    int window_width{1280};
    int window_height{720};
    bool vsync{true};
    // Window and taskbar icon of the game ("window.icon", ADR-0433): a project-relative PNG,
    // JPEG, TGA or BMP, ideally square (256x256 or smaller). Empty = the Gamut icon. Exports
    // also put it on the Windows executable when the export tools can (gamut export).
    std::string window_icon;
    // Rendering scalability: "low" | "medium" | "high" | "ultra" | "auto" (pick from the GPU and
    // RAM, ADR-0127; high when the GPU is unknown) and an optional resolution scale override
    // (0 = the tier's default).
    std::string render_quality{"auto"}; // ADR-0953: the machine picks its tier
    float render_scale{0.0f};
    // Dynamic resolution: target frame rate the player holds by lowering the 3D render scale
    // (down to `dynamic_resolution_min`); 0 disables it.
    int target_fps{0};
    float dynamic_resolution_min{0.5f};
    // Temporal upscaling of a reduced render scale on TAA tiers (rendering.temporal_upscale,
    // ADR-0055); false keeps bilinear scaling.
    bool temporal_upscale{true};
    // Phones and tablets (rendering.mobile_quality / rendering.mobile_target_fps): the tier and
    // frame-rate target the player uses there instead of the desktop ones. Mobile GPUs share
    // power and heat with the CPU, so the defaults hold 30 fps. "auto" (the default, ADR-0127)
    // picks the tier from the phone's GPU family and RAM, medium when the GPU is unknown.
    std::string mobile_quality{"auto"};
    // Resident texture + model memory the player keeps (rendering.asset_budget_mb, ADR-0088);
    // assets unused for about a second are evicted least recently used first. 0 = unlimited.
    // -1 = auto (the default, ADR-0302): unlimited on desktop; on phones a budget from system
    // RAM with texture streaming on (render::residency_policy).
    int asset_budget_mb{-1};
    // rendering.texture_budget_mb (ADR-1648): how many megabytes (10^6 bytes) of cooked textures
    // and models (models carry their textures) an export may ship before it warns, naming the
    // largest assets. 0 (the default) = no budget. Measured after the target profile, before zstd.
    double texture_budget_mb{0.0};
    // rendering.texture_streaming (ADR-0089): textures keep only the mip levels their on-screen
    // size needs, and the budget drops top levels of in-use textures before going over.
    bool texture_streaming{false};
    // rendering.preview_textures (ADR-0501): "off" (the default) samples the cooked textures in
    // Studio and `gamut run`; "desktop" samples what an export for that target
    // ships (assets::ShippedTextures: block-compressed 3D-surface textures, dropped variants),
    // so editor visuals and GPU memory match the exported game. Exported games ignore it.
    std::string preview_textures{"off"};
    int mobile_target_fps{30};
    // rendering.background_fps (ADR-1525): the desktop player's frame-rate cap while its window
    // is not focused (0 = no cap). A minimised, hidden or covered window skips rendering and runs
    // at most this rate, or 30 when it is 0.
    int background_fps{30};
    // Input actions ("input" section); projects without one use the engine defaults.
    gameplay::InputMap input = gameplay::default_input_map();
    // Version of the game's save data ("save_version"); raise it when the shape of saved data
    // changes and register a migration (save.migrate) from the previous version.
    std::uint32_t save_version{1};
    // Locale whose string table (assets/localization/<locale>.vstrings) is used first and fills
    // in keys other locales lack ("default_locale").
    std::string default_locale{"en"};
    // In-game developer console, opened with the backquote key (ADR-1001): "off", "development"
    // (gamut run and Studio, not exported games) or "always" (exported games too). Key
    // "developer_console", written only when it is not "development".
    std::string developer_console{"development"};
    // Script API the project's scripts are written for ("script_api", ADR-0155). New projects
    // get the engine's current version; projects saved before the key existed read as 1.0.
    script::ApiVersion script_api{script::kScriptApiVersion};
    // Collision layers ("physics" section, ADR-0505). Names are shown wherever a collider picks
    // a layer or a mask; unnamed layers show their number. Bit j of physics_layer_matrix[i]
    // lets layer i collide with layer j; the matrix is kept symmetric and applies on top of
    // each collider's own mask, in 3D and 2D, in Studio's Play and in the game.
    std::array<std::string, kPhysicsLayers> physics_layer_names{"Default"};
    std::array<std::uint32_t, kPhysicsLayers> physics_layer_matrix{
        kAllPhysicsLayers, kAllPhysicsLayers, kAllPhysicsLayers, kAllPhysicsLayers, kAllPhysicsLayers, kAllPhysicsLayers,
        kAllPhysicsLayers, kAllPhysicsLayers, kAllPhysicsLayers, kAllPhysicsLayers, kAllPhysicsLayers, kAllPhysicsLayers,
        kAllPhysicsLayers, kAllPhysicsLayers, kAllPhysicsLayers, kAllPhysicsLayers};
    // Multiplayer replication (\"network\" section, ADR-0506): applied by Studio's Play as host,
    // `gamut serve` and the player's --host. Defaults match net::ServerOptions.
    struct Network {
        float snapshot_rate{30.0f};          // transform snapshots per second per client (1-120)
        int snapshot_budget{1200};           // bytes per snapshot packet (200-60000)
        float client_bandwidth_kbps{0.0f};   // outgoing cap per client; 0 = unlimited
        float priority_distance{0.0f};       // metres at which snapshot priority halves; 0 = off
        friend bool operator==(const Network&, const Network&) = default;
    } network;
    json::Value extra = json::Value::object(); // unknown keys preserved verbatim
};

// Copies the project's replication settings onto a net::ServerOptions (a template so the
// project module does not depend on networking).
template <typename ServerOptions>
void apply_network_settings(const ProjectSettings& s, ServerOptions& o) {
    o.snapshot_rate = s.network.snapshot_rate;
    o.snapshot_budget = static_cast<std::uint32_t>(s.network.snapshot_budget);
    o.client_bandwidth_kbps = s.network.client_bandwidth_kbps;
    o.priority_distance = s.network.priority_distance;
}

struct TemplateInfo {
    std::string id;           // "3d", "2d", "simulation"
    std::string display_name;
    std::string description;
    bool characters{false}; // has a player character: TemplateOptions::character applies
    bool listed{true};      // offered to users; false: an internal test fixture (ADR-2506)
};

// Choices made when creating a project from a template.
struct TemplateOptions {
    // Starter character (gamut/project/characters.hpp) for templates with `characters`: "mannequin_m"
    // (default, the one starter character) or "none" for a plain capsule body without a skinned character.
    std::string character{kDefaultCharacter};
    // The player character's head (ADR-0247): "auto" (the character's default), "on" (helmet) or "off" (bare head). Companions keep their defaults.
    std::string helmet{"auto"};
};

// The templates offered to users (New Project, `gamut new`, `gamut templates`): Empty 3D and
// Empty 2D since ADR-2506.
[[nodiscard]] const std::vector<TemplateInfo>& templates();
// Any template by id, including the unlisted sample scenes kept as test fixtures (ADR-2506);
// null when unknown. Project::create accepts every id this finds.
[[nodiscard]] const TemplateInfo* find_template(std::string_view id);
// Every template, listed or not (tests that cover them all).
[[nodiscard]] const std::vector<TemplateInfo>& all_templates();
// Fills `scene` with the template's starter content (cleared first).
[[nodiscard]] Status build_template_scene(std::string_view template_id, scene::Scene& scene,
                                          const TemplateOptions& options = {});

struct TemplateFile {
    std::string path; // project-relative, e.g. "assets/scripts/player.luau"
    std::string content;
};
// Extra files (scripts) a template writes next to its scene.
[[nodiscard]] std::vector<TemplateFile> template_files(std::string_view template_id,
                                                      const TemplateOptions& options = {});

// Registers the serializers of every engine component a project scene may contain (gameplay
// behaviours, scripts). Idempotent; call before loading scenes.
void register_components();

class Project {
public:
    // Creates a new project in `directory` (must not exist or be empty).
    [[nodiscard]] static Result<Project> create(const fs::Path& directory, std::string_view name,
                                                std::string_view template_id, const TemplateOptions& options = {});
    // Opens a project folder or its `gamut.project` file.
    [[nodiscard]] static Result<Project> open(const fs::Path& path);
    [[nodiscard]] static bool is_project_dir(const fs::Path& directory);

    [[nodiscard]] Status save() const;

    [[nodiscard]] const fs::Path& root() const noexcept { return root_; }
    // Where development runs (editor play mode, `gamut run`, `gamut simulate`) keep save games:
    // `.gamut/saves`, separate from the saves of the exported game.
    [[nodiscard]] fs::Path dev_save_directory() const { return root_ / ".gamut" / "saves"; }
    [[nodiscard]] fs::Path file() const { return root_ / kProjectFileName; }
    [[nodiscard]] fs::Path assets_dir() const { return root_ / "assets"; }
    [[nodiscard]] fs::Path scenes_dir() const { return root_ / "scenes"; }
    [[nodiscard]] fs::Path cache_dir() const { return root_ / ".gamut"; }
    [[nodiscard]] ProjectSettings& settings() noexcept { return settings_; }
    [[nodiscard]] const ProjectSettings& settings() const noexcept { return settings_; }

    // Sandboxed resolution of project-relative paths (rejects absolute paths and '..').
    [[nodiscard]] Result<fs::Path> resolve(std::string_view relative) const;
    // Project-relative, forward-slash form of a path inside the project; empty if outside.
    [[nodiscard]] std::string relative(const fs::Path& path) const;
    [[nodiscard]] Result<fs::Path> startup_scene_path() const { return resolve(settings_.startup_scene); }
    // All *.vscene files under scenes/ (project-relative, sorted).
    [[nodiscard]] std::vector<std::string> scenes() const;

private:
    fs::Path root_;
    ProjectSettings settings_;
};

// The project's "bridges" section: helper processes scripts start with `bridge.open(name)`,
//   "bridges": {"sim": {"command": ["dotnet", "${env:SIM_DLL:-tools/sim.dll}", "serve", "--saves", "${saves}/sim"],
//                       "working_directory": "${project}", "discard_stderr": false}}
// Variables: ${project} (project root), ${saves} (the run's save folder), ${env:NAME} and
// ${env:NAME:-fallback}. A relative program path containing '/' is resolved against the project.
[[nodiscard]] Result<process::LaunchOptions> bridge_launch(const Project& project, std::string_view name,
                                                           const fs::Path& save_directory);
// Expands the variables above in one string.
[[nodiscard]] Result<std::string> expand_bridge_variables(std::string_view text, const fs::Path& project_root,
                                                          const fs::Path& save_directory);

// Recently opened projects (most recent first), persisted in the user data directory.
class RecentProjects {
public:
    explicit RecentProjects(fs::Path file = default_file());
    [[nodiscard]] static fs::Path default_file();
    [[nodiscard]] const std::vector<fs::Path>& entries() const noexcept { return entries_; }
    void add(const fs::Path& project_root);
    void remove(const fs::Path& project_root);
    [[nodiscard]] Status save() const;

private:
    fs::Path file_;
    std::vector<fs::Path> entries_;
    static constexpr std::size_t kMax = 16;
};

} // namespace gamut::project
