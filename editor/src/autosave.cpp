// SPDX-License-Identifier: Apache-2.0
// Autosave and crash recovery: unsaved scene edits are written periodically to
// <project>/.gamut/autosave/<scene>.vscene; a copy newer than its scene file is offered for
// recovery when the scene is opened again.
#include "gamut/editor/editor.hpp"

#include "gamut/core/log.hpp"
#include "gamut/project/project.hpp"

#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <format>

namespace gamut::editor {

namespace sfs = std::filesystem;

namespace {
// File name of the autosave copy of a project-relative path. Separators become '~' as they always
// have ('\\' too: on Windows it names the same file as '/'), and '~', '%' and ':' are escaped, so
// "a/b", "a~b" and "a:b" no longer share one copy that each overwrites and each one's Discard
// deletes (ADR-1430). Paths without those three characters keep their old file names.
std::string autosave_key(std::string_view path) {
    std::string key;
    key.reserve(path.size());
    for (const char c : path) {
        if (c == '/' || c == '\\') key += '~';
        else if (c == '~') key += "%7E";
        else if (c == '%') key += "%25";
        else if (c == ':') key += "%3A";
        else key += c;
    }
    return key;
}
} // namespace

fs::Path Editor::autosave_path(std::string_view scene_path) const {
    if (!project_) return {};
    std::string key = scene_path.empty() ? std::string("untitled") : autosave_key(scene_path);
    if (!key.ends_with(project::kSceneExtension)) key += project::kSceneExtension;
    return project_->root() / ".gamut" / "autosave" / key;
}

// The scene autosave protects: the one being edited or, while a prefab is open, the scene set
// aside for it (ADR-1277). The prefab stage has its own slot (ADR-1428, below).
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
    if (project_ && scene_ && prefab_stage_ && undo_.dirty()) { // the open prefab too (ADR-1428)
        if (auto st = autosave_prefab_now(); st.ok())
            summary += std::format("; unsaved prefab edits were autosaved, open {} to recover them", prefab_stage_->path);
        else
            summary += "; prefab autosave failed: " + st.error().message;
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
    update_prefab_autosave(dt);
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

// ---- prefab stage autosave (ADR-1428) ----
// The stage scene (the prefab's instance plus the scene's camera, sun and environment for
// context) is written as a scene file; its name is "Prefab: <path>", so a copy names its prefab.

fs::Path Editor::prefab_autosave_path(std::string_view prefab_path) const {
    if (!project_) return {};
    return project_->root() / ".gamut" / "autosave" / "prefabs" / (autosave_key(prefab_path) + std::string(project::kSceneExtension));
}

Status Editor::autosave_prefab_now() {
    if (!project_ || !scene_ || !prefab_stage_) return make_error(ErrorCode::InvalidArgument, "no prefab is open");
    const fs::Path path = prefab_autosave_path(prefab_stage_->path);
    std::error_code ec;
    sfs::create_directories(path.parent_path(), ec);
    GAMUT_TRY_STATUS(scene_->save_file(path));
    prefab_autosaved_revision_ = undo_.revision();
    prefab_autosave_written_ = prefab_stage_->path;
    prefab_autosave_timer_ = 0;
    return {};
}

void Editor::remove_prefab_autosave(std::string_view prefab_path) {
    if (!project_ || prefab_path.empty()) return;
    std::error_code ec;
    sfs::remove(prefab_autosave_path(prefab_path), ec);
    if (prefab_autosave_written_ == prefab_path) prefab_autosave_written_.clear();
    if (prefab_recovery_ && prefab_recovery_->scene == prefab_path) prefab_recovery_.reset();
}

void Editor::update_prefab_autosave(float dt) {
    if (!prefab_stage_) {
        prefab_autosave_timer_ = 0;
        return;
    }
    if (prefab_recovery_) return; // the copy waits for Recover or Discard
    if (!undo_.dirty()) {
        // Saved, or every edit undone: the copy is stale.
        if (!prefab_autosave_written_.empty()) remove_prefab_autosave(prefab_autosave_written_);
        prefab_autosave_timer_ = 0;
        return;
    }
    if (autosave_seconds_ <= 0 || sequence_previewing() || animation_previewing()) return;
    prefab_autosave_timer_ += dt;
    if (prefab_autosave_timer_ < autosave_seconds_ ||
        (prefab_autosave_written_ == prefab_stage_->path && prefab_autosaved_revision_ == undo_.revision()))
        return;
    if (auto st = autosave_prefab_now(); !st.ok()) {
        prefab_autosave_timer_ = 0;
        notify("prefab autosave failed: " + st.error().message, true);
    } else {
        GAMUT_LOG_INFO("editor", "autosaved prefab {}", prefab_stage_->path);
    }
}

void Editor::check_prefab_recovery() {
    prefab_recovery_.reset();
    prefab_autosave_written_.clear();
    prefab_autosave_timer_ = 0;
    if (!project_ || safe_mode_ || !prefab_stage_) return;
    const fs::Path copy = prefab_autosave_path(prefab_stage_->path);
    std::error_code ec;
    if (!sfs::is_regular_file(copy, ec)) return;
    const auto copy_time = sfs::last_write_time(copy, ec);
    if (ec) return;
    if (const assets::AssetRecord* rec = db_ ? db_->find(prefab_stage_->asset) : nullptr) {
        const auto prefab_time = sfs::last_write_time(db_->source_path(*rec), ec);
        if (!ec && prefab_time >= copy_time) {
            sfs::remove(copy, ec); // the prefab was saved after the copy
            return;
        }
    }
    const auto age = std::chrono::duration_cast<std::chrono::seconds>(sfs::file_time_type::clock::now() - copy_time).count();
    prefab_recovery_ = Recovery{prefab_stage_->path, copy, std::max<std::int64_t>(age, 0)};
}

Status Editor::recover_prefab_autosave() {
    if (!prefab_recovery_) return make_error(ErrorCode::NotFound, "no prefab autosave to recover");
    const Recovery r = *prefab_recovery_;
    prefab_recovery_.reset();
    if (!prefab_stage_ || prefab_stage_->path != r.scene) return make_error(ErrorCode::InvalidArgument, "open " + r.scene + " to recover it");
    auto s = std::make_unique<scene::Scene>();
    GAMUT_TRY_STATUS(s->load_file(r.file));
    // The prefab's root is the stage's instance of this prefab.
    Uuid root;
    for (const scene::Entity e : s->roots())
        if (const auto* inst = s->world().get<scene::PrefabInstance>(e); inst && inst->prefab == prefab_stage_->asset) {
            root = s->uuid(e);
            break;
        }
    if (root.is_nil()) return make_error(ErrorCode::ParseError, "the autosaved copy of " + r.scene + " has no instance of the prefab");
    end_sequence_preview();
    end_animation_preview();
    end_ik_posing();
    gizmo_cancel();
    pending_before_.clear();
    pending_dirty_ = false;
    s->update_transforms();
    scene_ = std::move(s);
    prefab_stage_->root = root;
    undo_ = UndoStack{};
    undo_.mark_unsaved(); // recovered edits are not in the prefab yet
    prefab_autosave_written_ = r.scene; // the copy stays until Save prefab or Discard
    prefab_autosaved_revision_ = undo_.revision();
    selection_ = {root};
    update_title();
    notify("Recovered unsaved changes to the prefab " + r.scene);
    return {};
}

void Editor::discard_prefab_autosave() {
    if (!prefab_recovery_) return;
    std::error_code ec;
    sfs::remove(prefab_recovery_->file, ec);
    prefab_recovery_.reset();
}

std::vector<std::string> Editor::prefab_autosaves() const {
    std::vector<std::string> out;
    if (!project_) return out;
    std::error_code ec;
    const fs::Path dir = project_->root() / ".gamut" / "autosave" / "prefabs";
    for (sfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->path().extension() != project::kSceneExtension) continue;
        // The copy's scene name says which prefab it holds; the file name is only a key.
        auto text = fs::read_text(it->path());
        if (!text) continue;
        auto doc = json::parse(*text);
        if (!doc) continue;
        const std::string name = (*doc)["name"].as_string_or("");
        constexpr std::string_view kPrefix = "Prefab: ";
        if (name.starts_with(kPrefix) && name.size() > kPrefix.size()) out.push_back(name.substr(kPrefix.size()));
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void Editor::draw_prefab_recovery_modal() {
    if (!prefab_recovery_ || !prefab_stage_ || pending_action_ != Pending::None || recovery_) return;
    if (!ImGui::IsPopupOpen("Recover Prefab Changes")) ImGui::OpenPopup("Recover Prefab Changes");
    if (!ImGui::BeginPopupModal("Recover Prefab Changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    const std::int64_t age = prefab_recovery_ ? prefab_recovery_->age_s : 0;
    const std::string when = age < 10 ? std::string("just now")
                             : age < 90 ? std::format("{} seconds ago", age)
                             : age < 5400 ? std::format("{} minutes ago", age / 60)
                                          : std::format("{} hours ago", age / 3600);
    ImGui::Text("Gamut found unsaved changes to the prefab %s (autosaved %s).", prefab_recovery_->scene.c_str(), when.c_str());
    ImGui::TextDisabled("The editor closed without saving them (crash or forced quit).");
    ImGui::Spacing();
    if (ImGui::Button("Recover", ImVec2(110, 0))) {
        ImGui::CloseCurrentPopup();
        if (auto st = recover_prefab_autosave(); !st.ok()) notify("recovery failed: " + st.error().message, true);
    }
    ImGui::SameLine();
    if (ImGui::Button("Discard", ImVec2(110, 0))) {
        ImGui::CloseCurrentPopup();
        discard_prefab_autosave();
    }
    ImGui::EndPopup();
}

void Editor::draw_recovery_modal() {
    draw_prefab_recovery_modal();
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
