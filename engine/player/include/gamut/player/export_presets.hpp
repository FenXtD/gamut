// SPDX-License-Identifier: Apache-2.0
// Export presets (ADR-0965): named, saved export settings per target, the way Godot keeps
// export_presets.cfg and Unity keeps build profiles. They live in <project>/export_presets.json,
// beside gamut.project, so they are versioned with the game and never packed into it (only
// assets/ is scanned):
//   {"version": 1, "presets": [{"name": "Linux release", "target": "desktop",
//     "output": "../MyGame Export/linux", "executable_name": "MyGame", "compression_level": 19,
//     "compress_textures": true, "bundle": "auto", "signing_key": "../keys/release.key"}, ...]}
// Relative paths (output, signing_key) are relative to the project folder. A key file path is
// stored, never the key.
#pragma once
#include "gamut/core/fs.hpp"
#include "gamut/core/result.hpp"
#include "gamut/player/export.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::player {

inline constexpr std::string_view kExportPresetsFile = "export_presets.json";

struct ExportPreset {
    std::string name;
    // "desktop" (this OS's player), "web" (browser folder) or "all" (pack with the cooked
    // cache as is, ADR-0149).
    std::string target{"desktop"};
    std::string output;            // folder; relative = from the project folder
    std::string executable_name;   // empty = from the project name
    bool pack_only{false};         // always true for "all"
    std::string bundle{"auto"};    // auto, app, appimage or none (desktop only)
    std::string platform{"auto"};  // desktop OS: auto (the player's, else this one), windows, macos or linux (ADR-2623)
    bool compress{true};
    int compression_level{12};     // 1..19
    bool compress_textures{true};
    std::string signing_key;       // Ed25519 key file; relative = from the project folder
    // Code signing and notarisation hooks (ADR-2622): argument lists as in ExportOptions, for
    // example ["codesign", "--force", "--options", "runtime", "--sign", "Developer ID Application: Me", "{path}"].
    std::vector<std::string> sign_command;
    std::vector<std::string> notarize_command;
};

// Targets in the order Studio offers them.
[[nodiscard]] std::span<const std::string_view> export_preset_targets() noexcept;
// Whether a target ships a player executable (desktop and web) or only a pack.
[[nodiscard]] bool export_target_ships_player(std::string_view target) noexcept;

// A preset's problems, empty when it can be used (unknown target or bundle, empty name or
// output, compression level out of range).
[[nodiscard]] std::vector<std::string> validate_export_preset(const ExportPreset& preset);

// The presets of a project, in file order. A missing file is no presets; a malformed file is an
// error naming it.
[[nodiscard]] Result<std::vector<ExportPreset>> load_export_presets(const fs::Path& project_root);
// Writes all presets (atomically), replacing the file. Names must be unique.
[[nodiscard]] Status save_export_presets(const fs::Path& project_root, std::span<const ExportPreset> presets);
[[nodiscard]] const ExportPreset* find_export_preset(std::span<const ExportPreset> presets, std::string_view name) noexcept;

// The ExportOptions a preset stands for, with paths resolved against the project folder.
[[nodiscard]] Result<ExportOptions> export_options_for(const ExportPreset& preset, const fs::Path& project_root);

} // namespace gamut::player
