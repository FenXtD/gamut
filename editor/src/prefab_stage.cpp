// Prefab mode (ADR-0577): a prefab opened on its own. The scene being
// edited is set aside with its undo history, selection and camera; the stage scene holds one
// instance of the prefab plus copies of the scene's camera, sun and environment for context.
// Save writes the instance back with apply_instance, so nested prefabs and variants keep their
// structure, and leaving updates every instance in the scene. Opening a prefab from inside one
// goes a level deeper (ADR-1518): Back returns to the prefab it was opened from, as in Unity's
// prefab stage breadcrumbs.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/gameplay/gameplay.hpp"

#include <imgui.h>

#include <algorithm>
#include <format>
#include <string>
#include <vector>

namespace gamut::editor {

namespace tk = ui::tokens;
using namespace scene;

namespace {

// Roots of `from` that set the look of the view (camera, directional light, environment), so a
// prefab is seen under the same light and, for 2D scenes, the same orthographic camera.
void copy_context(const Scene& from, Scene& to) {
    for (const Entity e : from.roots()) {
        const auto& w = from.world();
        if (w.get<PrefabInstance>(e)) continue;
        const auto* light = w.get<LightComponent>(e);
        const bool context = w.get<CameraComponent>(e) || (light && light->type == LightComponent::Type::Directional) ||
                             w.get<gameplay::EnvironmentComponent>(e);
        if (!context) continue;
        (void)to.restore_entity(from.save_entity(e));
    }
}

} // namespace

Entity Editor::prefab_stage_root() {
    if (!prefab_stage_ || !scene_) return kNullEntity;
    return scene_->find(prefab_stage_->root);
}

Status Editor::open_prefab(const Uuid& asset) {
    if (!db_ || !scene_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop playing to open a prefab");
    const assets::AssetRecord* rec = db_->find(asset);
    if (!rec || rec->kind != assets::AssetKind::Prefab)
        return make_error(ErrorCode::NotFound, "prefab asset " + asset.to_string() + " not found");
    if (prefab_stage_ && prefab_stage_->asset == asset) return {};
    if (prefab_stage_)
        for (const auto& l : prefab_stage_->parents)
            if (l.asset == asset) return make_error(ErrorCode::InvalidArgument, l.path + " is already open; go back to it");
    auto prefab = load_prefab(asset);
    if (!prefab) return std::move(prefab).error();
    const std::string path = rec->path;

    auto stage = std::make_unique<Scene>();
    stage->name = "Prefab: " + path;
    copy_context(prefab_stage_ ? *prefab_stage_->scene : *scene_, *stage);
    InstantiateOptions o; // at the prefab's own position, so the root Transform can be edited and saved
    auto root = scene::instantiate(*stage, *prefab, asset, o);
    if (!root) return std::move(root).error();
    stage->update_transforms();
    const Uuid root_uuid = stage->uuid(*root);

    end_sequence_preview();
    end_animation_preview();
    end_ik_posing();
    gizmo_cancel();
    if (pending_dirty_) { // an Inspector edit in flight belongs to the scene being set aside
        record_edit("Edit", std::move(pending_before_));
        pending_before_.clear();
        pending_dirty_ = false;
    }
    if (prefab_stage_) {
        // One level deeper (ADR-1518): the open prefab waits, unsaved edits and all. Its edits are
        // autosaved now, since only the innermost prefab is autosaved while nested.
        if (undo_.dirty() && project_ && !safe_mode_) (void)autosave_prefab_now();
        PrefabStage::Level l;
        l.asset = prefab_stage_->asset;
        l.path = prefab_stage_->path;
        l.root = prefab_stage_->root;
        l.scene = std::move(scene_);
        l.undo = std::move(undo_);
        l.selection = selection_;
        l.camera = camera_;
        prefab_stage_->parents.push_back(std::move(l));
        prefab_autosave_written_.clear(); // the outer prefab's copy stays on disk for recovery
    } else {
        PrefabStage st;
        st.scene = std::move(scene_);
        st.scene_path = scene_path_;
        st.undo = std::move(undo_);
        st.selection = selection_;
        st.camera = camera_;
        prefab_stage_ = std::move(st);
    }
    prefab_stage_->asset = asset;
    prefab_stage_->path = path;
    prefab_stage_->root = root_uuid;
    scene_ = std::move(stage);
    scene_path_ = path;
    undo_ = UndoStack{};
    undo_.mark_saved();
    selection_ = {root_uuid};
    prefab_close_prompt_ = false;
    frame_selected();
    update_title();
    notify("Editing prefab " + path);
    check_prefab_recovery(); // unsaved edits a crash left behind (ADR-1428)
    return {};
}

Status Editor::save_prefab() {
    if (!prefab_stage_) return make_error(ErrorCode::InvalidArgument, "no prefab is open");
    if (pending_dirty_) {
        record_edit("Edit", std::move(pending_before_));
        pending_before_.clear();
        pending_dirty_ = false;
    }
    const Entity root = prefab_stage_root();
    if (root.is_null()) return make_error(ErrorCode::InvalidArgument, "the prefab's root was deleted; undo to bring it back");
    const Uuid asset = prefab_stage_->asset;
    auto previous = load_prefab(asset);
    if (!previous) return std::move(previous).error();
    // apply_instance clears the overrides it folds in; the stage keeps its undo history, which
    // still restores earlier states of the instance (saved again on the next Save).
    // The root's Transform is part of the edit too: new instances start from it, while instances
    // already placed in scenes keep their own placement (it is always an instance override).
    json::Value root_transform;
    {
        const json::Value saved = scene_->save_subtree(root);
        if (saved.is_array() && saved.size() > 0)
            if (const json::Value* t = saved[0]["components"].find("Transform")) root_transform = *t;
    }
    auto applied = apply_instance(*scene_, root, *previous, asset, prefab_loader());
    if (!applied) return std::move(applied).error();
    if (!root_transform.is_null() && applied->entities.is_array() && applied->entities.size() > 0) {
        json::Value first = applied->entities[0];
        json::Value comps = first["components"];
        if (comps.is_object()) {
            comps.set("Transform", std::move(root_transform));
            first.set("components", std::move(comps));
            applied->entities.as_array()[0] = std::move(first);
        }
    }
    GAMUT_TRY_STATUS(write_prefab_asset(asset, *applied));
    if (std::find(prefab_stage_->saved.begin(), prefab_stage_->saved.end(), asset) == prefab_stage_->saved.end())
        prefab_stage_->saved.push_back(asset);
    undo_.mark_saved();
    remove_prefab_autosave(prefab_stage_->path); // ADR-1428
    update_title();
    notify("Saved prefab " + prefab_stage_->path);
    return {};
}

Status Editor::close_prefab(bool save) {
    if (!prefab_stage_) return {};
    if (save && dirty()) GAMUT_TRY_STATUS(save_prefab());
    const Uuid asset = prefab_stage_->asset;
    // Discard drops the autosaved copy too, unless the recovery offer is still open (ADR-1428).
    if (prefab_recovery_) prefab_recovery_.reset();
    else if (!save) remove_prefab_autosave(prefab_stage_->path);
    prefab_autosave_written_.clear();
    end_sequence_preview();
    end_animation_preview();
    end_ik_posing();
    gizmo_cancel();
    pending_before_.clear();
    pending_dirty_ = false;
    if (!prefab_stage_->parents.empty()) {
        // Back to the prefab this one was opened from (ADR-1518).
        PrefabStage::Level l = std::move(prefab_stage_->parents.back());
        prefab_stage_->parents.pop_back();
        prefab_close_prompt_ = false;
        prefab_stage_->asset = l.asset;
        prefab_stage_->path = l.path;
        prefab_stage_->root = l.root;
        scene_ = std::move(l.scene);
        scene_path_ = l.path;
        undo_ = std::move(l.undo);
        selection_ = std::move(l.selection);
        camera_ = l.camera;
        // Its instances of the prefabs saved inside follow them. That is not an edit of this
        // prefab (it only refers to them), so a clean stage stays clean.
        const bool was_dirty = undo_.dirty();
        bool updated = false;
        for (const Uuid& a : prefab_stage_->saved) {
            if (a == l.asset) continue;
            if (auto n = update_prefab_instances(a); !n) notify("Updating instances failed: " + n.error().message, true);
            else updated = updated || *n > 0;
        }
        if (updated && !was_dirty) undo_.mark_saved();
        if (undo_.dirty()) prefab_autosave_written_ = prefab_stage_->path; // its copy from open_prefab
        for (auto it = selection_.begin(); it != selection_.end();)
            it = scene_->find(*it).is_null() ? selection_.erase(it) : it + 1;
        update_title();
        return {};
    }
    PrefabStage st = std::move(*prefab_stage_);
    prefab_stage_.reset();
    prefab_close_prompt_ = false;
    scene_ = std::move(st.scene);
    scene_path_ = std::move(st.scene_path);
    undo_ = std::move(st.undo);
    selection_ = std::move(st.selection);
    camera_ = st.camera;
    // Instances in the scene follow the saved prefabs (and prefabs nesting or based on them).
    if (std::find(st.saved.begin(), st.saved.end(), asset) == st.saved.end()) st.saved.push_back(asset);
    for (const Uuid& a : st.saved)
        if (auto n = update_prefab_instances(a); !n) notify("Updating instances failed: " + n.error().message, true);
    for (auto it = selection_.begin(); it != selection_.end();) // parts the prefab no longer has
        it = scene_->find(*it).is_null() ? selection_.erase(it) : it + 1;
    update_title();
    return {};
}

std::vector<std::string> Editor::prefab_stage_path() const {
    std::vector<std::string> out;
    if (!prefab_stage_) return out;
    for (const auto& l : prefab_stage_->parents) out.push_back(l.path);
    out.push_back(prefab_stage_->path);
    return out;
}

bool Editor::prefab_parents_dirty() const noexcept {
    if (!prefab_stage_) return false;
    for (const auto& l : prefab_stage_->parents)
        if (l.undo.dirty()) return true;
    return false;
}

// The bar across the top of the Viewport in prefab mode: where you are, Save and Back.
void Editor::draw_prefab_stage_bar() {
    if (!prefab_stage_) return;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, tk::kAccentSoft);
    if (ImGui::BeginChild("##prefabstage", {0.0f, ImGui::GetFrameHeightWithSpacing() + 6.0f}, ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar)) {
        ImGui::SetCursorPos({8.0f, 3.0f});
        const bool nested = !prefab_stage_->parents.empty();
        const std::string back = nested ? "< Back to " + fs::Path(prefab_stage_->parents.back().path).stem().string() : "< Back to scene";
        if (ImGui::SmallButton(back.c_str())) {
            if (dirty()) prefab_close_prompt_ = true;
            else (void)close_prefab(false);
        }
        if (ImGui::IsItemHovered()) {
            if (prefab_stage_ && !prefab_stage_->parents.empty())
                ImGui::SetTooltip("Return to the prefab %s; its instances of this prefab update", prefab_stage_->parents.back().path.c_str());
            else
                ImGui::SetTooltip("Return to %s; its instances of this prefab update",
                                  prefab_stage_ && !prefab_stage_->scene_path.empty() ? prefab_stage_->scene_path.c_str() : "the scene");
        }
        if (prefab_stage_) {
            ImGui::SameLine();
            std::string crumbs = prefab_stage_->scene_path.empty() ? std::string("Untitled scene") : prefab_stage_->scene_path;
            for (const auto& l : prefab_stage_->parents) crumbs += std::format("  >  Prefab: {}{}", l.path, l.undo.dirty() ? " *" : "");
            crumbs += std::format("  >  Prefab: {}{}", prefab_stage_->path, dirty() ? " *" : "");
            ImGui::TextUnformatted(crumbs.c_str());
            ImGui::SameLine();
            ImGui::BeginDisabled(!dirty());
            if (ImGui::SmallButton("Save prefab")) {
                if (auto st = save_prefab(); !st) notify(st.error().message, true);
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Writes the prefab (Ctrl+S)");
            ImGui::SameLine();
            ImGui::TextDisabled("Camera, sun and environment come from the scene and are not saved.");
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    if (prefab_close_prompt_) ImGui::OpenPopup("Save prefab?");
    if (ImGui::BeginPopupModal("Save prefab?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(prefab_stage_ ? ("Save the changes to " + prefab_stage_->path + "?").c_str() : "Save the changes?");
        if (ImGui::Button("Save")) {
            if (auto st = close_prefab(true); !st) notify(st.error().message, true);
            prefab_close_prompt_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Discard")) {
            (void)close_prefab(false);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            prefab_close_prompt_ = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace gamut::editor
