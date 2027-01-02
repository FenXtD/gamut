// SPDX-License-Identifier: Apache-2.0
// Assets panel helpers: plain type names, search / type / folder filters and the folder list.
#include "gamut/editor/editor.hpp"
#include "import_presets_ui.hpp"
#include "gamut/assets/import_presets.hpp"
#include "gamut/assets/importers.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/ui/style.hpp"

#include <imgui.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <ranges>
#include <set>

namespace gamut::editor {

namespace tk = ui::tokens;

constexpr const char* kAssetPayload = "GAMUT_ASSET"; // matches the asset browser's drag source

namespace {

std::string folder_of(const std::string& path) {
    const auto slash = path.rfind('/');
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

bool in_folder(const std::string& path, const std::string& folder) {
    if (folder.empty()) return true;
    return path.size() > folder.size() && path.compare(0, folder.size(), folder) == 0 && path[folder.size()] == '/';
}

} // namespace

const char* Editor::asset_kind_label(assets::AssetKind kind) noexcept {
    switch (kind) {
    case assets::AssetKind::Texture:
        return "Image";
    case assets::AssetKind::Model:
        return "3D Model";
    case assets::AssetKind::Scene:
        return "Scene";
    case assets::AssetKind::Script:
        return "Script";
    case assets::AssetKind::Audio:
        return "Sound";
    case assets::AssetKind::Prefab:
        return "Prefab";
    case assets::AssetKind::Material:
        return "Material";
    case assets::AssetKind::Shader:
        return "Shader";
    case assets::AssetKind::SpriteSheet:
        return "Sprite Sheet";
    case assets::AssetKind::Tileset:
        return "Tile Set";
    case assets::AssetKind::Terrain:
        return "Terrain";
    case assets::AssetKind::BehaviorTree:
        return "Behavior Tree";
    case assets::AssetKind::Sequence:
        return "Sequence";
    case assets::AssetKind::StringTable:
        return "Translations";
    case assets::AssetKind::AnimController:
        return "Animation Controller";
    case assets::AssetKind::Dialogue:
        return "Dialogue";
    case assets::AssetKind::DataTable:
        return "Data Table";
    case assets::AssetKind::Curve:
        return "Curve";
    case assets::AssetKind::Groom:
        return "Groom";
    case assets::AssetKind::ProceduralGraph:
        return "Procedural Graph";
    default:
        return "Other";
    }
}

bool Editor::show_asset_in_assets(const Uuid& asset) {
    const assets::AssetRecord* r = db_ ? db_->find(asset) : nullptr;
    if (!r) return false;
    show_panel(Panel::Assets);
    if (!asset_visible(*r)) {
        asset_search_.clear();
        asset_kind_filter_.reset();
        asset_folder_ = folder_of(r->path); // its own folder, as in Unity's ping
        if (!asset_visible(*r)) asset_folder_.clear();
    }
    asset_focus_ = asset;
    asset_selection_ = {asset};
    asset_scroll_to_ = asset;
    return true;
}

Uuid Editor::entity_source_asset(scene::Entity e) {
    scene::Scene& s = active_scene();
    const auto& w = s.world();
    if (!w.alive(e)) return {};
    if (const auto* pi = w.get<scene::PrefabInstance>(e); pi && !pi->prefab.is_nil()) return pi->prefab;
    if (const auto* mr = w.get<scene::MeshRendererComponent>(e); mr && !mr->mesh_asset.is_nil()) return mr->mesh_asset;
    if (const auto* sp = w.get<scene::SpriteComponent>(e); sp && !sp->texture_asset.is_nil()) return sp->texture_asset;
    const auto by_path = [&](const std::string& path) -> Uuid {
        const assets::AssetRecord* r = db_ && !path.empty() ? db_->find_path(path) : nullptr;
        return r ? r->uuid : Uuid{};
    };
    if (const auto* sc = w.get<script::ScriptComponent>(e))
        if (const Uuid u = by_path(sc->script); !u.is_nil()) return u;
    if (const auto* au = w.get<audio::AudioSourceComponent>(e))
        if (const Uuid u = by_path(au->clip); !u.is_nil()) return u;
    return {};
}

bool Editor::asset_visible(const assets::AssetRecord& r) const {
    if (asset_kind_filter_ && r.kind != *asset_kind_filter_) return false;
    if (!in_folder(r.path, asset_folder_)) return false;
    if (asset_search_.empty()) return true;
    return asset_matches_query(r, parse_asset_query(asset_search_), asset_kind_label(r.kind)); // l:label terms (ADR-0591)
}

std::size_t Editor::asset_rows() const {
    if (!db_) return 0;
    const auto recs = db_->records();
    return static_cast<std::size_t>(
        std::count_if(recs.begin(), recs.end(), [&](const auto& r) { return asset_visible(r); }));
}

std::vector<std::string> Editor::asset_folders() const {
    std::set<std::string> out;
    if (db_) {
        for (const auto& r : db_->records())
            for (std::string f = folder_of(r.path); !f.empty(); f = folder_of(f))
                out.insert(f);
        // Empty folders exist only on disk; rescan them every couple of seconds (and after
        // folder changes, which reset the timer).
        const double now = ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0;
        if (disk_folders_time_ < 0.0 || now - disk_folders_time_ > 2.0 || now < disk_folders_time_) {
            disk_folders_.clear();
            std::error_code ec;
            const std::filesystem::path root = db_->assets_dir();
            for (auto it = std::filesystem::recursive_directory_iterator(root, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                const std::string name = it->path().filename().string();
                if (name.starts_with('.')) {
                    if (it->is_directory(ec)) it.disable_recursion_pending();
                    continue;
                }
                if (!it->is_directory(ec) || disk_folders_.size() >= 4096) continue;
                disk_folders_.push_back(std::filesystem::relative(it->path(), root, ec).generic_string());
            }
            disk_folders_time_ = now;
        }
        out.insert(disk_folders_.begin(), disk_folders_.end());
    }
    return {out.begin(), out.end()};
}

Status Editor::create_asset_folder(std::string_view relative) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    std::string rel(relative);
    while (rel.ends_with('/')) rel.pop_back();
    auto clean = fs::sanitize_relative(rel);
    if (rel.empty() || !clean || clean->empty())
        return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a valid folder name", relative));
    for (std::string_view part : std::views::split(std::string_view(*clean), '/') | std::views::transform([](auto r) {
             return std::string_view(r.begin(), r.end());
         }))
        if (part.empty() || part.starts_with('.') || part.find_first_of("\\:*?\"<>|") != std::string_view::npos)
            return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a valid folder name (no hidden names or special characters)", relative));
    const std::filesystem::path dir = db_->assets_dir() / *clean;
    std::error_code ec;
    if (std::filesystem::exists(dir, ec)) return make_error(ErrorCode::AlreadyExists, std::format("assets/{} already exists", *clean));
    std::filesystem::create_directories(dir, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot create assets/{}: {}", *clean, ec.message()));
    disk_folders_time_ = -1.0;
    asset_folder_ = *clean;
    notify("Created folder " + *clean + ". Drag assets onto it in the folder list to move them in.");
    return {};
}

Status Editor::delete_asset_folder(std::string_view relative) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    auto clean = fs::sanitize_relative(relative);
    if (!clean || clean->empty()) return make_error(ErrorCode::InvalidArgument, std::format("'{}' is not a folder in assets/", relative));
    const std::filesystem::path dir = db_->assets_dir() / *clean;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return make_error(ErrorCode::NotFound, std::format("assets/{} is not a folder", *clean));
    std::size_t files = 0;
    for (auto it = std::filesystem::recursive_directory_iterator(dir, ec); !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec))
        if (!it->is_directory(ec)) ++files;
    if (files > 0) {
        if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop play mode before deleting assets");
        if (in_folder(scene_path_, *clean) || in_folder(scene_path_, "assets/" + *clean))
            return make_error(ErrorCode::InvalidArgument,
                              std::format("the open scene {} is inside assets/{}; open another scene first", scene_path_, *clean));
        auto trashed = assets::trash_folder(*db_, *clean);
        if (!trashed) return std::move(trashed).error();
        cache_->clear();
        if (thumbnails_) thumbnails_->clear();
        if (asset_store_) asset_store_->invalidate_installed();
        refs_stale_ = true;
        if (!asset_focus_.is_nil() && !db_->find(asset_focus_)) asset_focus_ = {};
        disk_folders_time_ = -1.0;
        if (asset_folder_ == *clean || in_folder(asset_folder_, *clean)) asset_folder_ = folder_of(*clean);
        notify(std::format("Moved folder {} ({} asset{}) to the Trash (Assets > Trash... restores it)", *clean, trashed->assets,
                           trashed->assets == 1 ? "" : "s"));
        return {};
    }
    std::filesystem::remove_all(dir, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot remove assets/{}: {}", *clean, ec.message()));
    disk_folders_time_ = -1.0;
    if (asset_folder_ == *clean || in_folder(asset_folder_, *clean)) asset_folder_ = folder_of(*clean);
    notify("Removed empty folder " + *clean);
    return {};
}

void Editor::begin_delete_folder(std::string folder) {
    delete_folder_.clear();
    delete_folder_users_.clear();
    delete_folder_assets_ = 0;
    if (!db_ || folder.empty()) return;
    std::vector<Uuid> inside;
    for (const auto& r : db_->records())
        if (in_folder(r.path, folder)) inside.push_back(r.uuid);
    std::error_code ec;
    bool files = !inside.empty();
    const std::filesystem::path dir = db_->assets_dir() / folder;
    for (auto it = std::filesystem::recursive_directory_iterator(dir, ec); !files && !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec))
        files = !it->is_directory(ec);
    if (!files) {
        // Nothing to lose: remove it straight away, as before.
        if (auto st = delete_asset_folder(folder); !st.ok()) notify(st.error().message, true);
        return;
    }
    delete_folder_assets_ = inside.size();
    std::set<std::string> seen;
    for (const Uuid& u : inside)
        for (auto& user : asset_users(u))
            if (!in_folder(user.file, folder) && !in_folder(user.file, "assets/" + folder) && seen.insert(user.file).second)
                delete_folder_users_.push_back(std::move(user));
    delete_folder_ = std::move(folder);
}

void Editor::draw_delete_folder_dialog() {
    static constexpr const char* kPopup = "Delete Folder##delete_folder";
    if (delete_folder_.empty()) return;
    if (!ImGui::IsPopupOpen(kPopup)) ImGui::OpenPopup(kPopup);
    if (!ImGui::BeginPopupModal(kPopup, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::Text("Delete assets/%s and everything in it?", delete_folder_.c_str());
    ImGui::TextColored(tk::kTextMuted, "%zu asset%s, with sub-folders and any companion files.", delete_folder_assets_,
                       delete_folder_assets_ == 1 ? "" : "s");
    if (delete_folder_users_.empty()) {
        ImGui::TextColored(tk::kTextMuted, "Nothing outside this folder uses them.");
    } else {
        kit::icon(kit::Icon::Warning, tk::kWarning);
        ImGui::SameLine();
        ImGui::TextColored(tk::kWarning, "%zu file%s outside it still use%s them and will show them as missing:", delete_folder_users_.size(),
                           delete_folder_users_.size() == 1 ? "" : "s", delete_folder_users_.size() == 1 ? "s" : "");
        for (std::size_t i = 0; i < delete_folder_users_.size() && i < 8; ++i) ImGui::BulletText("%s", delete_folder_users_[i].file.c_str());
        if (delete_folder_users_.size() > 8) ImGui::TextColored(tk::kTextMuted, "and %zu more", delete_folder_users_.size() - 8);
    }
    ImGui::TextColored(tk::kTextMuted, "The folder goes to the Trash (Assets > Trash...) as one entry; Restore brings it all back.");
    ImGui::PushStyleColor(ImGuiCol_Button, tk::kDanger);
    ImGui::PushStyleColor(ImGuiCol_Text, tk::kSurfaceBase);
    const bool del = ImGui::Button("Move to Trash", ImVec2(140, 0)) || ImGui::IsKeyPressed(ImGuiKey_Enter, false);
    ImGui::PopStyleColor(2);
    if (del) {
        const std::string folder = std::move(delete_folder_);
        delete_folder_.clear();
        delete_folder_users_.clear();
        if (auto st = delete_asset_folder(folder); !st.ok()) notify(st.error().message, true);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        delete_folder_.clear();
        delete_folder_users_.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void Editor::begin_new_folder(std::string parent) {
    new_folder_parent_ = std::move(parent);
    new_folder_text_ = "New Folder";
    new_folder_error_.clear();
}

void Editor::draw_asset_folders(const std::vector<std::string>& folders) {
    const auto recs = db_ ? db_->records() : std::vector<assets::AssetRecord>{};
    const auto count = [&](const std::string& folder) {
        return std::count_if(recs.begin(), recs.end(), [&](const auto& r) { return in_folder(r.path, folder); });
    };
    const auto row = [&](const std::string& folder, std::string_view label, int depth, bool open_icon) {
        ImGui::PushID(folder.c_str());
        const bool selected = asset_folder_ == folder;
        const ImVec2 start = ImGui::GetCursorPos();
        if (ImGui::Selectable("##folder", selected)) asset_folder_ = folder;
        // Drop an asset on a folder to move it there (same as Rename or Move with a new folder).
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                Uuid id;
                std::memcpy(&id, p->Data, sizeof(Uuid));
                // Dragging one of several selected assets moves all of them (ADR-0589).
                if (const auto sel = selected_assets(); sel.size() > 1 && asset_selected(id)) {
                    std::vector<std::string> errors;
                    (void)move_assets_to_folder(sel, folder, &errors);
                    if (!errors.empty()) notify(std::format("{} of {} assets were not moved: {}", errors.size(), sel.size(), errors.front()), true);
                } else if (auto st = move_asset_to_folder(id, folder); !st.ok()) {
                    notify(st.error().message, true);
                }
            }
            ImGui::EndDragDropTarget();
        }
        if (!folder.empty() && ImGui::BeginPopupContextItem("##folder_menu")) {
            ImGui::TextDisabled("%s", folder.c_str());
            ImGui::Separator();
            if (ImGui::MenuItem("Rename or Move Folder...")) begin_rename_folder(folder);
            if (ImGui::MenuItem("New Folder Inside...")) begin_new_folder(folder);
            if (ImGui::MenuItem("New Script Here")) {
                if (auto id = create_script(folder + "/"); !id) notify("cannot create script: " + id.error().message, true);
                else if (const auto* rec = db_ ? db_->find(*id) : nullptr) (void)open_script(rec->path);
            }
            if (ImGui::MenuItem("Show in Folder"))
                if (auto st = show_in_file_manager("assets/" + folder); !st) notify(st.error().message, true);
            if (ImGui::MenuItem("Delete Folder...")) begin_delete_folder(folder);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Moves the folder and everything in it to the Trash, where Restore brings it back.");
            if (ImGui::MenuItem("Copy Path") && platform_) platform_->set_clipboard(folder);
            if (project_ && db_ && !db_->packaged() && ImGui::BeginMenu("Import Defaults")) {
                // ADR-0605: new assets in this folder and below take the chosen preset.
                std::string message;
                const std::string changed = import_presets_ui::folder_defaults_menu(project_->root(), folder, message);
                if (!changed.empty()) notify(std::format("New {} in {} use its default preset", changed == "gltf" ? "models" : "textures", folder));
                if (!message.empty()) notify(message.substr(1), true);
                ImGui::Separator();
                if (ImGui::MenuItem("Apply Defaults to Assets Here")) {
                    // Collect first: re-importing changes the record list.
                    std::vector<std::pair<Uuid, json::Value>> todo;
                    const std::string prefix = folder + "/";
                    for (const auto& r : db_->records()) {
                        if (!r.path.starts_with(prefix) || (r.importer != "texture" && r.importer != "gltf")) continue;
                        const auto d = assets::folder_default_for(project_->root(), r.path, r.importer);
                        const auto preset = d ? assets::find_import_preset(project_->root(), d->preset) : std::nullopt;
                        if (!preset || preset->importer != r.importer) continue;
                        json::Value next = assets::merge_settings(r.settings, preset->settings);
                        if (!(next == r.settings)) todo.emplace_back(r.uuid, std::move(next));
                    }
                    std::size_t failed = 0;
                    for (const auto& [id, next] : todo) {
                        const auto* r = db_->find(id);
                        if (!r) continue;
                        const Status st = r->importer == "texture"
                                              ? queue_texture_import_settings(id, assets::TextureImportSettings::from_json(next))
                                              : queue_model_import_settings(id, assets::ModelImportSettings::from_json(next));
                        failed += !st.ok();
                    }
                    notify(todo.empty() ? std::format("Every asset in {} already matches its default preset", folder)
                                        : std::format("Re-importing {} asset{} in {}{}", todo.size(), todo.size() == 1 ? "" : "s", folder,
                                                      failed ? std::format(" ({} failed)", failed) : std::string()),
                           failed > 0);
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Re-imports the textures and models already in this folder and below with the default preset each one would get if it were new");
                ImGui::EndMenu();
            }
            ImGui::EndPopup();
        }
        if (ImGui::IsItemHovered() && !folder.empty())
            ImGui::SetTooltip("Drop assets here to move them into %s. Right-click to rename the folder.", folder.c_str());
        ImGui::SetCursorPos(ImVec2(start.x + static_cast<float>(depth) * tk::kSpace4 * 2, start.y));
        kit::icon(open_icon ? kit::Icon::FolderOpen : kit::Icon::Folder, selected ? tk::kAccent : tk::kTextMuted);
        ImGui::SameLine(0, tk::kSpace2);
        ImGui::TextUnformatted(label.data(), label.data() + label.size());
        ImGui::SameLine(0, tk::kSpace2);
        ImGui::TextColored(tk::kTextDisabled, "%zu", static_cast<std::size_t>(count(folder)));
        ImGui::PopID();
    };
    row("", "All assets", 0, asset_folder_.empty());
    for (const std::string& f : folders) {
        const int depth = static_cast<int>(std::count(f.begin(), f.end(), '/')) + 1;
        const auto slash = f.rfind('/');
        const std::string name = slash == std::string::npos ? f : f.substr(slash + 1);
        // Nested folders show only while their parent (or something inside it) is selected.
        const std::string parent = folder_of(f);
        if (!parent.empty() && asset_folder_ != parent && !in_folder(asset_folder_, parent)) continue;
        row(f, name, depth, asset_folder_ == f || in_folder(asset_folder_, f));
    }
}

} // namespace gamut::editor
