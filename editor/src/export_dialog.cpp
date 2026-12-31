// SPDX-License-Identifier: Apache-2.0
// File > Export Game: packages the project into a folder that runs without Gamut
// (player::export_game, the same as `gamut export`), on a worker thread.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/ui/style.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>

namespace gamut::editor {

namespace tk = ui::tokens;
namespace sfs = std::filesystem;

namespace {

constexpr const char* kExportPopup = "Export Game";

std::string human_size(std::uint64_t bytes) {
    if (bytes >= 1024ull * 1024ull) return std::format("{:.1f} MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    if (bytes >= 1024ull) return std::format("{:.0f} KB", static_cast<double>(bytes) / 1024.0);
    return std::format("{} bytes", bytes);
}

} // namespace

fs::Path Editor::default_export_dir() const {
    if (!project_) return {};
    // Next to the project, not inside it: the exporter refuses folders inside the project (an
    // export there would be packed into the next export), so the old <project>/build default
    // failed on the first press of Export (ADR-0414).
    const fs::Path root = project_->root().lexically_normal();
    const fs::Path folder = root.has_filename() ? root : root.parent_path();
    return folder.parent_path() / (folder.filename().string() + " Export");
}

void Editor::open_export_dialog() {
    if (!project_) return;
    if (export_output_.empty()) export_output_ = default_export_dir().string();
    if (export_name_.empty()) export_name_ = player::executable_base_name(project_->settings().name);
    show_export_ = true;
    if (auto st = reload_export_presets(); !st) export_error_ = st.error().message;
    // Show the latest state of the project: the check runs while the dialog opens.
    if (!checking_project()) check_project();
}

void Editor::set_export_target(std::string_view target) {
    if (target == "desktop" || target == "web") export_target_ = std::string(target);
}

Status Editor::reload_export_presets() {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    auto presets = player::load_export_presets(project_->root());
    if (!presets) return std::move(presets).error();
    export_presets_ = std::move(presets).value();
    if (!player::find_export_preset(export_presets_, export_preset_)) export_preset_.clear();
    return {};
}

Status Editor::apply_export_preset(std::string_view name) {
    GAMUT_TRY_STATUS(reload_export_presets());
    const player::ExportPreset* p = player::find_export_preset(export_presets_, name);
    if (!p) return make_error(ErrorCode::NotFound, std::format("no export preset named '{}'", name));
    if (p->target == "all") return make_error(ErrorCode::Unsupported, "target 'all' presets are for `gamut export --preset`; Studio exports desktop or web");
    auto o = player::export_options_for(*p, project_->root());
    if (!o) return std::move(o).error();
    export_target_ = p->target;
    export_output_ = o->output.string();
    export_name_ = p->executable_name.empty() ? player::executable_base_name(project_->settings().name) : p->executable_name;
    export_settings_.compress_textures = p->compress_textures;
    export_settings_.compression_level = p->compression_level;
    export_settings_.signing_key = p->signing_key;
    export_preset_ = p->name;
    export_preset_name_ = p->name;
    return {};
}

Status Editor::save_export_preset(std::string name) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    while (!name.empty() && name.back() == ' ') name.pop_back();
    while (!name.empty() && name.front() == ' ') name.erase(name.begin());
    if (name.empty()) return make_error(ErrorCode::InvalidArgument, "give the preset a name");
    GAMUT_TRY_STATUS(reload_export_presets());
    player::ExportPreset p;
    p.name = name;
    p.target = export_target_;
    // Stored relative to the project when it sits next to it, so the preset works on every
    // machine that checks out the project (the default "<Name> Export" folder is "../<Name> Export").
    const fs::Path root = project_->root().lexically_normal();
    std::error_code ec;
    const fs::Path out = std::filesystem::absolute(fs::Path(export_output_), ec).lexically_normal();
    const fs::Path rel = out.lexically_relative(root);
    const std::string rel_s = rel.generic_string();
    const bool near = !rel_s.empty() && rel.root_path().empty() && !rel_s.starts_with("../../../");
    p.output = near ? rel_s : out.string();
    if (export_name_ != player::executable_base_name(project_->settings().name)) p.executable_name = export_name_;
    p.pack_only = false;
    p.compress_textures = export_settings_.compress_textures;
    p.compression_level = export_settings_.compression_level;
    p.signing_key = export_settings_.signing_key;
    if (auto problems = player::validate_export_preset(p); !problems.empty())
        return make_error(ErrorCode::InvalidArgument, problems.front());
    std::vector<player::ExportPreset> next = export_presets_;
    auto it = std::find_if(next.begin(), next.end(), [&](const player::ExportPreset& e) { return e.name == name; });
    if (it != next.end()) *it = p;
    else next.push_back(p);
    GAMUT_TRY_STATUS(player::save_export_presets(project_->root(), next));
    export_presets_ = std::move(next);
    export_preset_ = name;
    notify(std::format("Saved export preset '{}' in {}", name, player::kExportPresetsFile));
    return {};
}

Status Editor::delete_export_preset(std::string_view name) {
    GAMUT_TRY_STATUS(reload_export_presets());
    std::vector<player::ExportPreset> next = export_presets_;
    const auto removed = std::erase_if(next, [&](const player::ExportPreset& e) { return e.name == name; });
    if (removed == 0) return make_error(ErrorCode::NotFound, std::format("no export preset named '{}'", name));
    GAMUT_TRY_STATUS(player::save_export_presets(project_->root(), next));
    export_presets_ = std::move(next);
    if (export_preset_ == name) export_preset_.clear();
    return {};
}

bool Editor::web_player_available() {
    std::error_code ec;
    return sfs::is_regular_file(fs::executable_dir() / "web" / "gamut_web.wasm", ec);
}

Status Editor::start_export(const fs::Path& output, std::string executable_name) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (export_future_.valid()) return make_error(ErrorCode::InvalidArgument, "an export is already running");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop play mode before exporting");
    if (output.empty()) return make_error(ErrorCode::InvalidArgument, "choose a folder for the game");
    std::error_code ec;
    if (sfs::exists(output, ec) && !sfs::is_directory(output, ec))
        return make_error(ErrorCode::InvalidArgument, "the export location is a file, not a folder");
    if (sfs::is_directory(output, ec) && !sfs::is_empty(output, ec) && !player::holds_previous_export(output))
        return make_error(ErrorCode::AlreadyExists,
                          "the folder already has other files in it; pick an empty folder or a previous export");
    // Import anything stale here, on the UI thread, so the export does not write the asset
    // cache at the same time as the editor.
    if (db_) {
        (void)db_->refresh();
        (void)db_->import_all();
    }
    export_report_.reset();
    export_error_.clear();
    player::ExportOptions o;
    o.project = project_->root();
    o.output = output;
    o.executable_name = std::move(executable_name);
    o.compress_textures = export_settings_.compress_textures;
    o.allow_over_texture_budget = export_settings_.allow_over_texture_budget;
    o.compression_level = std::clamp(export_settings_.compression_level, 1, 19);
    if (!export_settings_.signing_key.empty()) {
        const fs::Path key(export_settings_.signing_key);
        o.signing_key = key.is_absolute() ? key : project_->root() / key;
    }
    if (export_target_ == "web") {
        o.target = "web"; // the web player ships in bin/web beside Studio
    } else {
        o.player_executable = options_.player_executable;
    }
    export_started_at_ = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    export_progress_ = std::make_shared<player::ExportProgress>();
    o.progress = export_progress_.get();
    export_future_ = std::async(std::launch::async, [o, keep = export_progress_] {
        (void)keep;
        return player::export_game(o);
    });
    return {};
}

bool Editor::cancel_export() {
    if (!export_future_.valid() || !export_progress_ || !export_progress_->cancellable()) return false;
    export_progress_->cancel = true;
    return true;
}

void Editor::poll_export() {
    if (!export_future_.valid()) return;
    if (export_future_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    auto r = export_future_.get();
    if (!r && r.error().code == ErrorCode::Cancelled) {
        notify("Export cancelled; the output folder was left as it was");
        set_task_outcome(BackgroundTaskKind::Export, BackgroundTaskOutcome::Cancelled, "the output folder was left as it was");
        return;
    }
    if (r) {
        export_report_ = std::move(r).value();
        complete_guide_step(GuideStep::Export);
        const fs::Path out = export_report_->executable.empty() ? export_report_->pack : export_report_->executable;
        notify_file(std::format("Exported the game to {}", out.parent_path().string()), out);
        set_task_outcome(BackgroundTaskKind::Export, BackgroundTaskOutcome::Done, "Exported to " + out.parent_path().string());
    } else {
        export_error_ = r.error().message;
        notify("export failed: " + export_error_, true);
        set_task_outcome(BackgroundTaskKind::Export, BackgroundTaskOutcome::Failed, export_error_);
    }
}

void Editor::wait_for_export() {
    if (!export_future_.valid()) return;
    export_future_.wait();
    poll_export();
}

void Editor::draw_export_dialog() {
    poll_export();
    if (show_export_) {
        ImGui::OpenPopup(kExportPopup);
        show_export_ = false;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    // Fixed width, height that follows the content: the dialog grows when the result or an error
    // appears instead of hiding the Export button behind a scrollbar.
    const float export_w = std::min(620.0f, vp->WorkSize.x - 40.0f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(export_w, 0.0f), ImVec2(export_w, vp->WorkSize.y - 40.0f));
    if (!ImGui::BeginPopupModal(kExportPopup, nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize)) return;
    const bool running = exporting();
    kit::heading("Export your game", tk::kTypeHeading);
    ImGui::PushTextWrapPos(0);
    // Name the platform: "this kind of computer" left beginners unsure who could play it.
#if defined(_WIN32)
    constexpr const char* kHostOs = "Windows PCs";
    constexpr const char* kStart = "players double-click the .exe inside";
#elif defined(__APPLE__)
    constexpr const char* kHostOs = "Macs";
    constexpr const char* kStart = "players open the program inside";
#else
    constexpr const char* kHostOs = "Linux computers";
    constexpr const char* kStart = "players run the program inside";
#endif
    const bool web_ok = web_player_available();
    if (!web_ok && export_target_ == "web") export_target_ = "desktop";
    const bool export_web = export_target_ == "web";
    // Presets (ADR-0965): saved settings per target, shared with `gamut export --preset`.
    ImGui::BeginDisabled(running);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Preset");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220);
    if (ImGui::BeginCombo("##export_preset", export_preset_.empty() ? "(none)" : export_preset_.c_str())) {
        if (ImGui::Selectable("(none)", export_preset_.empty())) export_preset_.clear();
        for (const player::ExportPreset& pr : export_presets_) {
            const std::string label = std::format("{}  ({})", pr.name, pr.target);
            if (ImGui::Selectable(label.c_str(), pr.name == export_preset_))
                if (auto st = apply_export_preset(pr.name); !st) export_error_ = st.error().message;
        }
        ImGui::EndCombo();
    }
    kit::tooltip("Saved in export_presets.json in the project folder; `gamut export <project> --preset NAME` uses the same file");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(160);
    ImGui::InputTextWithHint("##export_preset_name", "preset name", &export_preset_name_);
    ImGui::SameLine();
    if (ImGui::Button("Save Preset"))
        if (auto st = save_export_preset(export_preset_name_); !st) export_error_ = st.error().message;
    if (!export_preset_.empty()) {
        ImGui::SameLine();
        if (ImGui::Button("Delete"))
            if (auto st = delete_export_preset(export_preset_); !st) export_error_ = st.error().message;
    }
    ImGui::EndDisabled();
    ImGui::Dummy(ImVec2(0, tk::kSpace2));
    ImGui::BeginDisabled(running);
    if (ImGui::RadioButton(kHostOs, export_target_ == "desktop")) export_target_ = "desktop";
    ImGui::SameLine(0, tk::kSpace5);
    ImGui::BeginDisabled(!web_ok);
    if (ImGui::RadioButton("Web browsers", export_web)) export_target_ = "web";
    ImGui::EndDisabled();
    if (!web_ok && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("This copy of Gamut has no web player (the web folder beside Studio). See docs/WEB.md.");
    ImGui::EndDisabled();
    if (!web_ok) {
        // Say why the option is off without needing a hover (a disabled radio is easy to miss).
        ImGui::SameLine(0, tk::kSpace2);
        ImGui::TextDisabled("(not included in this copy of Gamut)");
    }
    if (export_web) {
        ImGui::TextColored(tk::kTextMuted, "Builds a folder for any web host: zip it and upload it to itch.io as an HTML "
                                           "game, or put it on your own site. Players need a browser with WebGL 2 "
                                           "(current Chrome, Edge, Firefox or Safari); nothing to install. Browsers do "
                                           "not open it straight from disk, so test it with a local web server.");
    } else {
        ImGui::TextColored(tk::kTextMuted, "Builds a folder with your game in it. It runs on %s without Gamut installed: share "
                                           "the whole folder (zip it first), then %s. For other computers, export on that "
                                           "system; for browsers, choose Web browsers.",
                           kHostOs, kStart);
    }
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, tk::kSpace3));

    ImGui::BeginDisabled(running);
    ImGui::TextUnformatted("Game name");
    ImGui::SameLine();
    ImGui::TextColored(tk::kTextMuted, "the name of the program players start");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##export_name", &export_name_);
    ImGui::TextUnformatted("Folder");
    ImGui::SameLine();
    ImGui::TextColored(tk::kTextMuted, "created if it does not exist");
    const float browse_w = ImGui::CalcTextSize("Browse...").x + ImGui::GetFrameHeight() + tk::kSpace5;
    ImGui::SetNextItemWidth(-browse_w - tk::kSpace2);
    ImGui::InputText("##export_out", &export_output_);
    ImGui::SameLine(0, tk::kSpace2);
    if (kit::icon_text_button("Browse...", kit::Icon::Folder, false, platform_ != nullptr)) {
        platform_->show_folder_dialog(window_, export_output_, [this](std::string path) {
            if (!path.empty()) export_output_ = std::move(path);
        });
    }
    if (ImGui::CollapsingHeader("Advanced")) {
        ImGui::Checkbox("Compress 3D textures for the GPU", &export_settings_.compress_textures);
        kit::tooltip("BC7 textures: about a quarter of the GPU memory. Cached in .gamut/export_cache.");
        ImGui::Checkbox("Export even over the texture budget", &export_settings_.allow_over_texture_budget);
        kit::tooltip("Over the project's texture budget (Project Settings > Performance) the export stops with the largest assets listed. Tick this to export anyway, with a warning.");
        ImGui::SetNextItemWidth(200);
        ImGui::SliderInt("Pack compression (zstd level)", &export_settings_.compression_level, 1, 19);
        kit::tooltip("Higher is smaller and slower to export; loading speed does not depend on it.");
        ImGui::SetNextItemWidth(-browse_w - tk::kSpace2);
        ImGui::InputTextWithHint("##export_key", "signing key file (optional, `gamut pack keygen`)", &export_settings_.signing_key);
        kit::tooltip("An Ed25519 key file: the pack is signed and the player refuses a pack not signed by it. Relative paths are from the project folder.");
    }
    ImGui::EndDisabled();
    ImGui::Dummy(ImVec2(0, tk::kSpace3));

    // Readiness: unsaved changes and known problems, before anyone waits for an export to fail.
    const std::size_t errors = problems_ ? problems_->errors() : 0;
    const bool unsaved = dirty();
    const auto line = [](kit::Icon ic, ImVec4 col, const std::string& text) {
        kit::icon(ic, col);
        ImGui::SameLine();
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(col, "%s", text.c_str());
        ImGui::PopTextWrapPos();
    };
    if (unsaved) line(kit::Icon::Warning, tk::kWarning, "This scene has unsaved changes. Export saves it first.");
    // Said before the press: the exporter refuses a folder inside the project.
    bool inside_project = false;
    if (!export_output_.empty()) {
        std::error_code ec;
        const fs::Path out = std::filesystem::absolute(fs::Path(export_output_), ec).lexically_normal();
        const std::string rel = out.lexically_relative(project_->root().lexically_normal()).generic_string();
        inside_project = !rel.empty() && rel != ".." && !rel.starts_with("../"); // ADR-1395
    }
    if (inside_project) {
        line(kit::Icon::Error, tk::kDanger, "Pick a folder outside the project folder: an export inside it would be packed into the next one.");
        if (ImGui::SmallButton("Use the suggested folder")) export_output_ = default_export_dir().string();
    }
    if (checking_project()) line(kit::Icon::Info, tk::kTextMuted, "Checking the project...");
    else if (errors > 0) {
        line(kit::Icon::Error, tk::kDanger,
             std::format("The project has {} error{}. Fix {} before exporting.", errors, errors == 1 ? "" : "s",
                         errors == 1 ? "it" : "them"));
        if (ImGui::SmallButton("Show Problems")) {
            show_panel(Panel::Problems);
            ImGui::CloseCurrentPopup();
        }
    } else if (problems_) {
        line(kit::Icon::Check, tk::kSuccess, "No problems found in the project.");
    }
    if (running) {
        const double t =
            std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() - export_started_at_;
        const player::ExportProgress* p = export_progress();
        const std::string what = p ? std::string(player::export_stage_label(p->stage.load())) : std::string("Exporting");
        line(kit::Icon::Export, tk::kInfo, std::format("{}... {:.0f} s", what, t));
        if (p) {
            ImGui::ProgressBar(p->fraction(), ImVec2(-1.0f, 0.0f));
            const bool can_cancel = p->cancellable() && !p->cancel.load();
            ImGui::BeginDisabled(!can_cancel);
            if (ImGui::SmallButton("Cancel Export")) (void)cancel_export();
            ImGui::EndDisabled();
            kit::tooltip(p->cancel.load() ? "Cancelling..."
                         : can_cancel     ? "Stops before anything is written; the output folder stays as it was"
                                          : "Too late to cancel: the export is writing its files");
        }
    } else if (!export_error_.empty()) {
        line(kit::Icon::Error, tk::kDanger, "Export failed: " + export_error_);
    } else if (export_report_) {
        const auto& r = *export_report_;
        const fs::Path folder = r.executable.empty() ? r.pack.parent_path().parent_path() : r.executable.parent_path();
        line(kit::Icon::Check, tk::kSuccess,
             std::format("Done: {} files, {} in {}", r.files, human_size(r.pack_bytes), folder.string()));
        if (r.executable.filename() == "index.html")
            ImGui::TextColored(tk::kTextMuted, "Upload the folder to a web host, or test it: python3 -m http.server in the folder, then open http://localhost:8000.");
        else if (!r.executable.empty())
            ImGui::TextColored(tk::kTextMuted, "Start %s to play.", r.executable.filename().string().c_str());
        for (const auto& w : r.warnings) line(kit::Icon::Warning, tk::kWarning, w);
        if (ImGui::SmallButton("Copy folder path") && platform_) platform_->set_clipboard(folder.string());
    }
    ImGui::Dummy(ImVec2(0, tk::kSpace3));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, tk::kSpace2));

    const bool can_export = !running && errors == 0 && !checking_project() && play_state_ == PlayState::Editing &&
                            !export_output_.empty() && !inside_project;
    const char* label = unsaved ? "Save and Export" : "Export";
    if (kit::icon_text_button(label, kit::Icon::Export, true, can_export, ImVec2(180, ImGui::GetFrameHeight() + tk::kSpace2))) {
        Status st;
        if (unsaved) {
            if (scene_path_.empty()) st = make_error(ErrorCode::InvalidArgument, "save the scene with File > Save Scene As first");
            else st = save_scene();
        }
        if (st.ok()) st = start_export(export_output_, export_name_);
        if (!st.ok()) export_error_ = st.error().message;
    }
    kit::mark_anchor("export.run");
    // A requested press waits for the project check that opening the dialog starts.
    if (export_run_request_ && !checking_project() && !running) {
        export_run_request_ = false;
        Status st;
        if (!can_export) st = make_error(ErrorCode::InvalidArgument, "the project cannot be exported yet");
        else if (unsaved && scene_path_.empty()) st = make_error(ErrorCode::InvalidArgument, "save the scene with File > Save Scene As first");
        else if (unsaved) st = save_scene();
        if (st.ok()) st = start_export(export_output_, export_name_);
        if (!st.ok()) export_error_ = st.error().message;
    }
    if (!can_export && !running) kit::tooltip("Fix the problems above first");
    ImGui::SameLine();
    if (kit::icon_text_button(running ? "Close (keeps exporting)" : "Close", kit::Icon::Close, false, true,
                              ImVec2(0, ImGui::GetFrameHeight() + tk::kSpace2)))
        ImGui::CloseCurrentPopup();
    kit::mark_anchor("export.close");
    if (export_close_request_ && !running) {
        export_close_request_ = false;
        ImGui::CloseCurrentPopup();
    }
    if (!running && ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

} // namespace gamut::editor
