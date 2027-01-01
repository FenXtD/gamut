// SPDX-License-Identifier: Apache-2.0
// Game export: turns a project into a self-contained, runnable folder.
//
//   <output>/<Executable>[.exe]          copy of gamut_player
//   <output>/game/game.vpak              project file, scenes, scripts, audio and cooked assets
//   <output>/game/shader_cache/          precompiled shaders the player reads first (ADR-1529)
//   <output>/THIRD_PARTY_NOTICES.txt     licenses of everything linked into the player
//   <output>/export.json                 manifest: engine version, file list, sizes, hashes
//
// Source textures and models are not shipped: only their cooked form (already mip-mapped and
// GPU-ready) is packed, so players never run importers. The exported player mounts game.vpak
// over its game folder (fs::mount) and opens the asset database in packaged mode.
#pragma once
#include "gamut/core/pack.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/result.hpp"

#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::player {

// Progress and cancellation of a running export (ADR-1629), shared with the thread that runs it.
// Stages up to Checking write nothing to the output folder, so a cancel there leaves it as it
// was; from Writing on the export runs to the end (a half-written export would not load).
enum class ExportStage : std::uint8_t { Starting, Importing, Packing, Checking, Writing, Player, Shaders, Finishing, Count };
[[nodiscard]] std::string_view export_stage_label(ExportStage stage) noexcept;
struct ExportProgress {
    std::atomic<bool> cancel{false};                          // set by the caller to stop the export
    std::atomic<ExportStage> stage{ExportStage::Starting};
    std::atomic<std::uint32_t> done{0}, total{0};             // items of the current stage (total 0 = unknown)
    // 0..1 over the whole export (stages weighted by their usual share of the time).
    [[nodiscard]] float fraction() const noexcept;
    [[nodiscard]] bool cancellable() const noexcept { return stage.load() < ExportStage::Writing; }
};

struct ExportOptions {
    fs::Path project;               // project folder or gamut.project
    fs::Path output;                // created if missing; must be empty or a previous export
    fs::Path player_executable;     // empty = gamut_player next to the running executable
    std::string executable_name;    // empty = sanitized project name
    bool include_player{true};      // false = pack only (e.g. when the platform build adds its own)
    // Texture profile of the target platform (assets::texture_export_profile): "all" ships the
    // cooked cache as is, "desktop" drops ASTC (ADR-0149).
    // "auto" (default): "desktop" when the host's desktop player is shipped, else "all".
    std::string target{"auto"};
    // Block-compress textures the target cannot sample compressed (ADR-0435): model textures and
    // textures of linear-filtered materials get BC7, using about
    // a quarter of the GPU memory. Results are cached in .gamut/export_cache.
    bool compress_textures{true};
    // Over rendering.texture_budget_mb the export fails (ADR-2499); true makes it a warning
    // instead, for a one-off build (`gamut export --allow-over-budget`).
    bool allow_over_texture_budget{false};
    // Packaging (ADR-0437): "app" wraps the export in a macOS application bundle
    // (<output>/<Name>.app, see bundle.hpp), "none" keeps the plain folder. "auto" (default):
    // "app" when a macOS host ships its player, else "none".
    std::string bundle{"auto"};
    // Desktop OS the export is for (ADR-2623): "windows", "macos" or "linux". "auto" (default):
    // the OS `player_executable` was built for, read from its header, else this one. Exporting for
    // another OS (cross-export) needs `player_executable` built for it; a player built for a
    // different OS than `platform` names fails the export. What depends on the OS follows it:
    // the .exe name, the "auto" bundle (.app for macOS), the shader backends baked, the plugin
    // libraries copied and the manifest's platform. Windows icon and version resources can only
    // be written on Windows; elsewhere they are skipped with a warning.
    std::string platform{"auto"};
    // Pack compression (ADR-0154): zstd per entry, entries that do not shrink by 3 % stay raw.
    bool compress{true};
    int compression_level{12};
    // Ed25519 key file (pack::save_signing_key) to sign game.vpak with; empty = unsigned. The
    // public key is recorded in export.json, and the player then refuses a pack not signed by it.
    fs::Path signing_key;
    // Platform code signing and notarisation (ADR-2622): argument lists (no shell), run in this
    // order once everything else is written, so a signature covers every file. In each argument
    // {path} becomes what ships (the .app bundle, the AppImage, else the executable), {executable}
    // the executable and {output} the output folder; they run in the output folder. Empty = not
    // run. A command that fails, or cannot be started, fails the export with its output.
    // `dry_run_hooks` lists them in ExportReport::hook_commands without running them.
    std::vector<std::string> sign_command;
    std::vector<std::string> notarize_command;
    bool dry_run_hooks{false};
    // Shader cache (ADR-1529): compile every surface shader and material graph of the project, and
    // the engine's built-in surface shaders, for the backends the shipped player uses, into
    // <game>/shader_cache, so players do not run glslang on first launch. Only with the player
    // and not for web exports.
    bool bake_shaders{true};
    // Optional progress and cancel flag (ADR-1629); must outlive the call. A cancel before the
    // Writing stage makes export_game fail with ErrorCode::Cancelled and write nothing.
    ExportProgress* progress{nullptr};
};

struct ExportReport {
    std::size_t files{0};             // entries in game.vpak
    std::size_t cooked_assets{0};     // textures/models shipped in cooked form
    std::uint64_t payload_bytes{0};   // sum of entry sizes
    std::uint64_t pack_bytes{0};      // size of game.vpak on disk
    fs::Path pack;
    fs::Path executable;              // empty when include_player is false
    fs::Path bundle;                  // the .app folder of a macOS bundle export, else empty
    std::string platform;             // "<os>-<arch>" the export is for, as in export.json (ADR-2623)
    std::size_t plugins{0};           // native plugins copied to game/plugins (ADR-0078)
    std::string target{"all"};
    std::uint64_t cooked_bytes_in{0};  // cooked asset bytes before the target profile
    std::uint64_t cooked_bytes_out{0}; // ... and as packed
    std::size_t textures_compressed{0}; // block-compressed by this export or its cache (ADR-0435)
    std::size_t compressed_entries{0};  // entries stored as zstd frames
    std::string signer;                // hex Ed25519 public key, empty when unsigned
    bool key_embedded{false};          // the signer is in the shipped executable's key slot (ADR-2622)
    std::vector<std::string> hook_commands; // sign, then notarize commands as run (or, dry run, as they would run)
    std::size_t baked_shaders{0};      // entries in <game>/shader_cache (ADR-1529)
    // rendering.texture_budget_mb in bytes (0 = none) and whether cooked_bytes_out went over it;
    // going over adds a warning naming the largest textures and models (ADR-1648).
    std::uint64_t texture_budget_bytes{0};
    bool over_texture_budget{false};
    std::vector<std::string> warnings;
};

// The texture profile an export uses: `target` itself, or for "auto"/empty "desktop" when the
// desktop player is shipped (its GPUs sample BC, not ASTC) and "all" for a pack-only export.
[[nodiscard]] std::string resolve_export_target(std::string_view target, bool include_player);
// "app", "appimage" or "none" for ExportOptions::bundle ("auto" resolves for `platform`, empty =
// the host: "app" for macOS with the player); empty when invalid.
[[nodiscard]] std::string resolve_export_bundle(std::string_view bundle, bool include_player, std::string_view platform = {});
// "windows", "linux" or "macos" for ExportOptions::platform ("auto"/"host"/empty = this OS);
// empty when invalid.
[[nodiscard]] std::string resolve_export_platform(std::string_view platform);
// The OS ("windows", "linux", "macos") and CPU ("x86_64", "arm64", "universal" for a multi-slice
// Mach-O, "other") an executable was built for, from its PE, ELF or Mach-O header (ADR-2623).
struct ExecutablePlatform {
    std::string os;
    std::string arch;
};
[[nodiscard]] Result<ExecutablePlatform> detect_executable_platform(const fs::Path& executable);

// Imports stale assets, validates every scene and script, then writes the export.
[[nodiscard]] Result<ExportReport> export_game(const ExportOptions& options);

// Name of the game folder next to an exported executable, and of the pack inside it.
inline constexpr std::string_view kGameFolder = "game";
inline constexpr std::string_view kPackFile = "game.vpak";

// License texts of the third-party code linked into the player (generated at build time).
[[nodiscard]] std::string_view third_party_notices() noexcept;

// File-system safe executable base name for a project name ("My Game!" -> "My_Game").
[[nodiscard]] std::string executable_base_name(std::string_view project_name);
// True when `folder` holds an earlier export that may be replaced: a plain export (export.json),
// a macOS <Game>.app bundle (ADR-0437) or a Linux AppImage (ADR-0439).
[[nodiscard]] bool holds_previous_export(const fs::Path& folder);

// How the player opens an exported game's pack (ADR-0154): `explicit_key` (hex) or else the
// key embedded in this executable (ADR-2622) or else the `signing_public_key` of the export.json
// next to `game_dir` becomes the only trusted signer. None = any unsigned pack, or a pack with a
// valid signature, is accepted. This catches a pack replaced or corrupted on disk; with the
// embedded key also a replaced export.json. A replaced executable is left to platform code signing.
[[nodiscard]] Result<pack::OpenOptions> pack_open_options(const fs::Path& game_dir, std::string_view explicit_key = {});

// Trusted pack key in the player executable (ADR-2622). The player carries a 64-byte slot (a
// 16-byte marker, the 32-byte key, 16 reserved bytes) that is blank in every build; a signed
// export writes the signer into the copy it ships, before the code signing hooks run, so the
// OS signature covers it. A player whose slot holds a key trusts only that key, whatever
// export.json says, so replacing export.json no longer lets another pack in; replacing the
// executable is what platform code signing detects.
inline constexpr std::size_t kEmbeddedKeySlotBytes = 64;
// The key in this executable's slot, or nullopt when blank (development builds, Studio, the CLI).
[[nodiscard]] std::optional<pack::PublicKey> embedded_pack_key() noexcept;
// Writes `key` into every slot of the executable file `executable` (one per architecture of a
// universal binary) and returns how many; NotFound when it has none.
[[nodiscard]] Result<std::size_t> embed_pack_key(const fs::Path& executable, const pack::PublicKey& key);
// The slot's marker, for tests that build a stand-in player.
[[nodiscard]] std::string embedded_key_marker();
// Fills this process's own slot; tests only.
void set_embedded_pack_key_for_tests(const std::optional<pack::PublicKey>& key) noexcept;

// Export hooks (ADR-2622). A command line split into arguments: blanks separate them, single
// or double quotes group them (\" and \\ inside double quotes); an unterminated quote is an error.
[[nodiscard]] Result<std::vector<std::string>> split_command_line(std::string_view line);
struct HookPaths {
    fs::Path path;       // {path}
    fs::Path executable; // {executable}
    fs::Path output;     // {output}
};
[[nodiscard]] std::vector<std::string> expand_hook(std::span<const std::string> command, const HookPaths& paths);
// Arguments joined with quotes where needed, for logs and dry runs.
[[nodiscard]] std::string format_command(std::span<const std::string> args);
// Runs one hook and waits for it; a non-zero exit is an error carrying the tail of its output.
[[nodiscard]] Status run_export_hook(std::string_view label, std::span<const std::string> args, const fs::Path& working_directory);

// Patches and DLC (ADR-2451): layer packs in `<game_dir>/dlc/` and `<game_dir>/patches/`, mounted
// over the game pack already mounted at `game_dir`. DLC goes first, then patches above it, each
// folder in file-name order, so a later patch wins. Layers open with the game pack's `options`
// (a signed game needs signed layers). A patch made for a different game pack (base id mismatch)
// is skipped with a warning, so a full update does not run with a stale patch; a plain pack or a
// malformed one in those folders is an error.
inline constexpr std::string_view kPatchFolder = "patches";
inline constexpr std::string_view kDlcFolder = "dlc";
struct MountedLayer {
    fs::Path file;
    pack::LayerInfo info;
    bool skipped{false}; // a patch for another game pack, or whose parent patch is missing (ADR-2516)
};
// pack::write_layer for exported games: a DLC layer leaves the game's asset index alone and
// carries its new asset records as `.gamut/assets.index.d/<name>.json` instead, which
// AssetDatabase::open_packaged merges. `gamut pack patch|dlc` uses this.
[[nodiscard]] Result<pack::LayerStats> write_game_layer(const pack::Pack& base, const pack::Pack& target, pack::LayerKind kind,
                                                        std::string_view name, const fs::Path& out,
                                                        const pack::WriteOptions& options = {},
                                                        const pack::Pack* after = nullptr); // ADR-2516 parent patch
// Patches mount in chain order (ADR-2516): one made from the game pack alone first, in file-name
// order, then each patch whose `parent` is already mounted; a patch whose parent is missing or
// skipped is skipped too. DLC mounts before every patch.
// Patches hold `game` as the base their delta entries decode against (ADR-2507); the reference
// overload does not own it, so the caller keeps it alive while the layers are mounted.
[[nodiscard]] Result<std::vector<MountedLayer>> mount_game_layers(const fs::Path& game_dir, std::shared_ptr<const pack::Pack> game,
                                                                  const pack::OpenOptions& options);
[[nodiscard]] Result<std::vector<MountedLayer>> mount_game_layers(const fs::Path& game_dir, const pack::Pack& game,
                                                                  const pack::OpenOptions& options);

} // namespace gamut::player

namespace gamut::player {
// Name of the baked shader cache folder inside the game folder (ADR-1529).
inline constexpr std::string_view kShaderCacheFolder = "shader_cache";
} // namespace gamut::player
