// SPDX-License-Identifier: Apache-2.0
// Autosave and crash recovery: unsaved scene edits are written periodically to
// <project>/.gamut/autosave/<scene>.vscene; a copy newer than its scene file is offered for
// recovery when the scene is opened again.
#include "gamut/editor/editor.hpp"

#include "gamut/core/log.hpp"
#include "gamut/project/project.hpp"

#include <imgui.h>

#include <chrono>
#include <format>

namespace gamut::editor {

namespace sfs = std::filesystem;

fs::Path Editor::autosave_path(std::string_view scene_path) const {
    if (!project_) return {};
    std::string key = scene_path.empty() ? std::string("untitled") : std::string(scene_path);
    for (char& c : key)
        if (c == '/' || c == '\\' || c == ':') c = '~';
    if (!key.ends_with(project::kSceneExtension)) key += project::kSceneExtension;
    return project_->root() / ".gamut" / "autosave" / key;
}

// The scene autosave protects: the one being edited or, while a prefab is open, the scene set
// aside for it (ADR-1277). The prefab stage itself has no recovery copy; its edits are saved
// into the prefab asset with Save.
namespace {
struct AutosaveTarget {
    const scene::Scene* scene;
    const std::string* path;
    const UndoStack* undo;
};
} // namespace

#define GAMUT_AUTOSAVE_TARGET()                                                                                   \
    (prefab_stage_ ? AutosaveTarget{prefab_stage_->scene.get(), &prefab_stage_->scene_path, &prefab_stage_->undo} \
                   : AutosaveTarget{scene_.get(), &scene_path_, &undo_})

Status Editor::autosave_now() {
    if (!project_ || !scene_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const AutosaveTarget t = GAMUT_AUTOSAVE_TARGET();
    if (!t.scene) return make_error(ErrorCode::InvalidArgument, "no scene open");
    const fs::Path path = autosave_path(*t.path);
    std::error_code ec;
    sfs::create_directories(path.parent_path(), ec);
    GAMUT_TRY_STATUS(t.scene->save_file(path));
    autosaved_revision_ = t.undo->revision();
    autosave_written_ = true;
    autosave_scene_ = *t.path;
    autosave_timer_ = 0;
    return {};
}

std::string Editor::save_for_fatal_error(std::string_view reason) {
    GAMUT_LOG_ERROR("editor", "{}", reason);
    std::string summary = "no unsaved edits";
    if (project_ && scene_ && GAMUT_AUTOSAVE_TARGET().undo->dirty()) {
        if (auto st = autosave_now(); st.ok())
            summary = std::format("unsaved edits were autosaved to {}; reopen the scene to recover them",
                                  autosave_path(autosave_scene_).string());
        else
            summary = "autosave failed: " + st.error().message;
    }
    GAMUT_LOG_ERROR("editor", "{}", summary);
    return summary;
}

void Editor::remove_autosave(std::string_view scene_path) {
    if (!project_) return;
    std::error_code ec;
    sfs::remove(autosave_path(scene_path), ec);
    if (recovery_ && recovery_->scene == scene_path) recovery_.reset();
}

void Editor::update_autosave(float dt) {
    if (!project_ || !scene_ || safe_mode_) return; // never overwrite the copy a normal start offers
    const AutosaveTarget t = GAMUT_AUTOSAVE_TARGET();
    if (!t.undo->dirty()) {
        // Saved, or every edit undone: the copy is stale.
        if (autosave_written_) {
            remove_autosave(autosave_scene_);
            autosave_written_ = false;
        }
        autosave_timer_ = 0;
        return;
    }
    if (autosave_seconds_ <= 0 || sequence_previewing() || animation_previewing()) return; // previewed poses are not authored edits
    autosave_timer_ += dt;
    if (autosave_timer_ < autosave_seconds_ ||
        (autosave_written_ && autosave_scene_ == *t.path && autosaved_revision_ == t.undo->revision()))
        return;
    if (auto st = autosave_now(); !st.ok()) {
        autosave_timer_ = 0; // retry after another interval
        notify("autosave failed: " + st.error().message, true);
    } else {
        GAMUT_LOG_INFO("editor", "autosaved {}", t.path->empty() ? std::string("untitled scene") : *t.path);
    }
}

void Editor::check_recovery() {
    recovery_.reset();
    autosave_written_ = false;
    autosave_timer_ = 0;
    if (!project_ || safe_mode_) return; // autosaves stay on disk for a normal start
    const fs::Path copy = autosave_path(scene_path_);
    std::error_code ec;
    if (!sfs::is_regular_file(copy, ec)) return;
    const auto copy_time = sfs::last_write_time(copy, ec);
    if (ec) return;
    if (!scene_path_.empty()) {
        if (auto file = project_->resolve(scene_path_); file && sfs::exists(*file, ec)) {
            const auto scene_time = sfs::last_write_time(*file, ec);
            if (!ec && scene_time >= copy_time) {
                sfs::remove(copy, ec); // the scene was saved after the copy (e.g. by another tool)
                return;
            }
        }
    }
    const auto age = std::chrono::duration_cast<std::chrono::seconds>(sfs::file_time_type::clock::now() - copy_time).count();
    recovery_ = Recovery{scene_path_, copy, std::max<std::int64_t>(age, 0)};
}

Status Editor::recover_autosave() {
    if (!recovery_) return make_error(ErrorCode::NotFound, "no autosave to recover");
    const Recovery r = *recovery_;
    auto s = std::make_unique<scene::Scene>();
    if (auto st = s->load_file(r.file); !st.ok()) {
        recovery_.reset();
        return st;
    }
    set_scene(std::move(s), r.scene);
    undo_.mark_unsaved(); // recovered edits are not in the scene file yet
    autosave_written_ = true; // the copy stays until the user saves or discards
    autosave_scene_ = r.scene;
    autosaved_revision_ = undo_.revision();
    recovery_.reset();
    update_title();
    notify("Recovered unsaved changes to " + (r.scene.empty() ? std::string("the untitled scene") : r.scene));
    return {};
}

void Editor::discard_autosave() {
    if (!recovery_) return;
    std::error_code ec;
    sfs::remove(recovery_->file, ec);
    recovery_.reset();
}

void Editor::draw_recovery_modal() {
    if (!recovery_ || pending_action_ != Pending::None) return;
    if (!ImGui::IsPopupOpen("Recover Unsaved Changes")) ImGui::OpenPopup("Recover Unsaved Changes");
    if (!ImGui::BeginPopupModal("Recover Unsaved Changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    const std::int64_t age = recovery_ ? recovery_->age_s : 0;
    const std::string when = age < 10 ? std::string("just now")
                             : age < 90 ? std::format("{} seconds ago", age)
                             : age < 5400 ? std::format("{} minutes ago", age / 60)
                                          : std::format("{} hours ago", age / 3600);
    ImGui::Text("Gamut found unsaved changes to %s (autosaved %s).",
                recovery_->scene.empty() ? "an untitled scene" : recovery_->scene.c_str(), when.c_str());
    ImGui::TextDisabled("The editor closed without saving them (crash or forced quit).");
    ImGui::Spacing();
    if (ImGui::Button("Recover", ImVec2(110, 0))) {
        ImGui::CloseCurrentPopup();
        if (auto st = recover_autosave(); !st.ok()) notify("recovery failed: " + st.error().message, true);
    }
    ImGui::SameLine();
    if (ImGui::Button("Discard", ImVec2(110, 0))) {
        ImGui::CloseCurrentPopup();
        discard_autosave();
    }
    ImGui::EndPopup();
}

} // namespace gamut::editor
#undef GAMUT_AUTOSAVE_TARGET
