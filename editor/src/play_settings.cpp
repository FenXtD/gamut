// SPDX-License-Identifier: Apache-2.0
// Play > Language and Play > Time Scale are kept per project (ADR-1059) in the project's .gamut
// folder (local to this computer, not part of the game or its exports), so the language a
// translator tests in and the speed a designer plays at survive a Studio restart.
#include "gamut/editor/editor.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>

namespace gamut::editor {
namespace {

fs::Path play_settings_file(const project::Project& p) { return p.root() / ".gamut" / "play_settings.json"; }

} // namespace

void Editor::load_play_settings() {
    play_locale_.clear();
    play_time_scale_ = 1.0f;
    if (!project_) return;
    auto text = fs::read_text(play_settings_file(*project_), 64u << 10);
    if (!text) return;
    auto doc = json::parse(*text);
    if (!doc || !doc->is_object()) return;
    play_locale_ = (*doc)["language"].as_string_or("");
    const float scale = (*doc)["time_scale"].as_float(1.0f);
    play_time_scale_ = std::isnan(scale) ? 1.0f : std::clamp(scale, 0.05f, 4.0f);
}

void Editor::save_play_settings() const {
    if (!project_) return;
    const fs::Path file = play_settings_file(*project_);
    std::error_code ec;
    if (play_locale_.empty() && play_time_scale_ == 1.0f) { // defaults: nothing to remember
        std::filesystem::remove(file, ec);
        return;
    }
    json::Value doc = json::Value::object();
    doc.set("format", "gamut.play_settings");
    doc.set("version", 1);
    if (!play_locale_.empty()) doc.set("language", play_locale_);
    if (play_time_scale_ != 1.0f) doc.set("time_scale", static_cast<double>(play_time_scale_));
    std::filesystem::create_directories(file.parent_path(), ec);
    (void)fs::write_text_atomic(file, json::stringify(doc, true) + "\n");
}

} // namespace gamut::editor
