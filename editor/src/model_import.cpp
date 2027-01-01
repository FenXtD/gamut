// Model import settings in Studio (ADR-0499): the .meta fields a developer changes for nearly every
// imported model (unit scale, LODs, texture compression, lights and cameras), applied with a
// re-import that swaps the result into the open scene like a change on disk.
#include "gamut/editor/editor.hpp"
#include "import_presets_ui.hpp"

#include "gamut/assets/skeleton.hpp"
#include "gamut/ui/style.hpp"

#include <imgui.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <future>
#include <chrono>
#include <cstdio>
#include <optional>
#include <set>

namespace gamut::editor {

namespace {

// The same refresh a file change triggers, for one re-imported asset.
runtime::HotReloadReport reimported(const Uuid& uuid, const std::string& path) {
    runtime::HotReloadReport r;
    r.changed.push_back(path + ".meta");
    r.reimported.push_back(uuid);
    r.reimported_paths.push_back(path);
    return r;
}


// The clip list (ADR-0574): one row per imported clip, each a range of a clip in the file.
void draw_clip_list(std::vector<assets::ClipImportSettings>& list, const std::vector<Editor::FileClip>& file) {
    ImGui::SeparatorText("Clips");
    if (file.empty() && list.empty()) {
        ImGui::TextDisabled("The file has no animation clips.");
        return;
    }
    if (list.empty()) {
        ImGui::TextDisabled("%zu clips, imported as they are in the file.", file.size());
        if (ImGui::Button("Edit clip list")) // one entry per file clip, ready to rename, split or skip
            for (const auto& f : file) list.push_back({f.name, f.name, 0.0f, -1.0f, false});
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Rename clips, split a long take into ranges, or skip clips");
        return;
    }
    const auto duration = [&](const std::string& n) {
        for (const auto& f : file)
            if (f.name == n) return f.duration;
        return -1.0f;
    };
    std::optional<std::size_t> remove, split;
    const ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit;
    if (ImGui::BeginTable("##clips", 7, flags)) {
        ImGui::TableSetupColumn("From");
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, 150.0f);
        ImGui::TableSetupColumn("Start (s)", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableSetupColumn("End (s)", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableSetupColumn("Loop", ImGuiTableColumnFlags_WidthFixed, 72.0f);
        ImGui::TableSetupColumn("Skip");
        ImGui::TableSetupColumn("");
        ImGui::TableHeadersRow();
        for (std::size_t i = 0; i < list.size(); ++i) {
            auto& c = list[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(120.0f);
            if (ImGui::BeginCombo("##src", c.source.c_str())) {
                for (const auto& f : file)
                    if (ImGui::Selectable(f.name.c_str(), f.name == c.source)) c.source = f.name;
                ImGui::EndCombo();
            }
            if (const float d = duration(c.source); d >= 0.0f && ImGui::IsItemHovered()) ImGui::SetTooltip("%.3g s in the file", d);
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(c.skip);
            ImGui::SetNextItemWidth(-1.0f);
            char name[128];
            std::snprintf(name, sizeof(name), "%s", c.name.c_str());
            if (ImGui::InputTextWithHint("##name", c.source.c_str(), name, sizeof(name))) c.name = name;
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::InputFloat("##start", &c.start, 0.0f, 0.0f, "%.3f")) c.start = std::max(c.start, 0.0f);
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            const bool to_end = c.end < 0.0f;
            if (to_end) {
                if (ImGui::Button("to end", {-1.0f, 0.0f})) c.end = std::max(duration(c.source), c.start + 1.0f);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Up to the end of the file's clip; click to set an end");
            } else {
                ImGui::InputFloat("##end", &c.end, 0.0f, 0.0f, "%.3f");
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("A negative end runs to the end of the file's clip");
            }
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            {
                // ADR-0588: Default leaves looping to the Animator or controller state that plays it.
                // ADR-1052: Ping-Pong plays forward, then backward, and repeats.
                static constexpr const char* kLoop[] = {"Default", "Loop", "Once", "Ping-Pong"};
                int mode = !c.loop ? 0 : !*c.loop ? 2 : c.ping_pong ? 3 : 1;
                if (ImGui::Combo("##loop", &mode, kLoop, 4)) {
                    c.loop = mode == 0 ? std::optional<bool>{} : std::optional<bool>{mode != 2};
                    c.ping_pong = mode == 3;
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Loop, Once or Ping-Pong is saved on the clip and wins over the Animator's Loop and\n"
                                      "controller states that do not set Loop themselves. Ping-Pong plays forward, then back.");
            }
            ImGui::EndDisabled();
            ImGui::TableNextColumn();
            ImGui::Checkbox("##skip", &c.skip);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Do not import this clip");
            ImGui::TableNextColumn();
            if (ImGui::SmallButton("Split")) split = i;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Cut this range in two at its middle; adjust Start and End after");
            ImGui::SameLine();
            if (ImGui::SmallButton("Remove")) remove = i;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (split) (void)Editor::split_clip_entry(list, *split, file);
    else if (remove) list.erase(list.begin() + static_cast<std::ptrdiff_t>(*remove));
    if (!file.empty() && ImGui::SmallButton("Add range")) list.push_back({file.front().name, "", 0.0f, -1.0f, false});
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Another clip cut from a clip in the file");
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear list")) list.clear();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Import every clip as it is in the file");
    ImGui::TextDisabled("Clips the list does not name are imported unchanged. Cut ranges sample cubic curves linearly.");
    for (const auto& p : Editor::clip_list_problems(list, file)) ImGui::TextColored(ui::tokens::kWarning, "%s", p.c_str());
}

struct ModelSkinRef {
    const assets::ModelSkin* skin{nullptr};
};
ModelSkinRef skin_of(const assets::CookedModel& m, std::int32_t index) {
    return {index >= 0 && static_cast<std::size_t>(index) < m.skins.size() ? &m.skins[static_cast<std::size_t>(index)] : nullptr};
}

} // namespace

Status Editor::set_model_import_settings(const Uuid& model, const assets::ModelImportSettings& settings) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* rec = db_->find(model);
    if (!rec || rec->kind != assets::AssetKind::Model)
        return make_error(ErrorCode::NotFound, "model asset " + model.to_string() + " not found");
    if (db_->packaged()) return make_error(ErrorCode::InvalidArgument, "packaged projects cannot be re-imported");
    const std::string path = rec->path; // records move when the database changes
    const json::Value previous = rec->settings;
    // Round trip through from_json so out-of-range values are clamped exactly as the importer
    // would read them, and what the .meta holds is what was imported.
    const json::Value next = assets::ModelImportSettings::from_json(settings.to_json()).to_json();
    if (next == previous) return {};
    GAMUT_TRY_STATUS(db_->set_settings(model, next));
    if (cache_) cache_->wait_loads(); // no background decode may read the cooked file meanwhile
    std::vector<std::string> messages;
    auto imported = db_->import(model, &messages);
    for (const auto& m : messages) notify(m, !imported);
    if (!imported) {
        // Keep the project consistent: the .meta goes back to what the cooked model was built with.
        if (auto st = db_->set_settings(model, previous); !st) notify(st.error().message, true);
        return std::move(imported).error();
    }
    (void)apply_asset_changes(reimported(model, path));
    notify("Updated import settings of " + path);
    return {};
}

Status Editor::queue_model_import_settings(const Uuid& model, const assets::ModelImportSettings& settings) {
    if (!imports_) return set_model_import_settings(model, settings);
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* rec = db_->find(model);
    if (!rec || rec->kind != assets::AssetKind::Model)
        return make_error(ErrorCode::NotFound, "model asset " + model.to_string() + " not found");
    if (db_->packaged()) return make_error(ErrorCode::InvalidArgument, "packaged projects cannot be re-imported");
    const std::string path = rec->path;
    const json::Value current = rec->settings;
    const json::Value next = assets::ModelImportSettings::from_json(settings.to_json()).to_json();
    if (next == current) return {};
    return queue_settings_reimport(model, path, current, next);
}

Status Editor::queue_texture_import_settings(const Uuid& texture, const assets::TextureImportSettings& settings) {
    if (!imports_) return set_texture_import_settings(texture, settings);
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* rec = db_->find(texture);
    if (!rec || rec->kind != assets::AssetKind::Texture)
        return make_error(ErrorCode::NotFound, "texture asset " + texture.to_string() + " not found");
    if (db_->packaged()) return make_error(ErrorCode::InvalidArgument, "packaged projects cannot be re-imported");
    const std::string path = rec->path;
    const json::Value current = rec->settings;
    // Round trip as the importer reads it, so equal settings queue nothing.
    const json::Value next = assets::TextureImportSettings::from_json(settings.to_json()).to_json();
    if (next == current) return {};
    return queue_settings_reimport(texture, path, current, next);
}

bool Editor::import_pending_in_queue(const Uuid& asset) const {
    if (!imports_) return false;
    if (pending_model_settings_.contains(asset)) return true;
    for (const auto& item : imports_->items())
        if (item.uuid == asset && (item.state == assets::ImportState::Queued || item.state == assets::ImportState::Running))
            return true;
    return false;
}

Status Editor::queue_settings_reimport(const Uuid& asset, const std::string& path, const json::Value& current,
                                       const json::Value& next) {
    GAMUT_TRY_STATUS(db_->set_settings(asset, next));
    // A change queued while an earlier one is still pending keeps the oldest settings to go back to:
    // those are what the cooked file on disk was built with.
    PendingModelSettings& pending = pending_model_settings_.try_emplace(asset, PendingModelSettings{current, path, false}).first->second;
    model_settings_results_.erase(asset);
    if (imports_->enqueue({assets::ImportRequest{asset, path}}) == 0) {
        // Already listed. A queued import re-reads the .meta before it runs; a running one was
        // built from the old settings, so it is queued again when it ends (poll_imports).
        for (const auto& item : imports_->items())
            if (item.uuid == asset && item.state == assets::ImportState::Running) pending.requeue = true;
    }
    return {};
}

std::size_t Editor::copy_changed_model_settings(const assets::ModelImportSettings& original,
                                                const assets::ModelImportSettings& edited,
                                                assets::ModelImportSettings& target) {
    std::size_t n = 0;
    const auto copy = [&](auto member) {
        if (!(original.*member == edited.*member)) {
            target.*member = edited.*member;
            ++n;
        }
    };
    using S = assets::ModelImportSettings;
    copy(&S::scale);
    copy(&S::generate_tangents);
    copy(&S::import_textures);
    copy(&S::max_texture_size);
    copy(&S::texture_compression);
    copy(&S::rgba8_max_size);
    copy(&S::optimize_meshes);
    copy(&S::lods);
    copy(&S::lod_error);
    copy(&S::virtual_geometry);
    copy(&S::virtual_geometry_min_triangles);
    copy(&S::import_lights);
    copy(&S::import_cameras);
    copy(&S::light_intensity_scale);
    copy(&S::keyframe_reduction);
    copy(&S::keyframe_rotation_error);
    copy(&S::keyframe_error);
    copy(&S::blend_as);
    return n;
}

std::size_t Editor::queue_model_import_changes(std::span<const Uuid> targets, const assets::ModelImportSettings& original,
                                               const assets::ModelImportSettings& edited, std::string* error) {
    std::size_t queued = 0;
    for (const Uuid& t : targets) {
        const assets::AssetRecord* rec = db_ ? db_->find(t) : nullptr;
        if (!rec || rec->kind != assets::AssetKind::Model) continue;
        auto s = assets::ModelImportSettings::from_json(rec->settings);
        if (copy_changed_model_settings(original, edited, s) == 0) continue;
        if (auto st = queue_model_import_settings(t, s); !st) {
            if (error && error->empty()) *error = st.error().message;
            continue;
        }
        ++queued;
    }
    return queued;
}

std::optional<Editor::ModelSettingsResult> Editor::take_model_settings_result(const Uuid& model) {
    const auto it = model_settings_results_.find(model);
    if (it == model_settings_results_.end()) return std::nullopt;
    ModelSettingsResult r = std::move(it->second);
    model_settings_results_.erase(it);
    return r;
}

Result<Editor::ModelImportSummary> Editor::model_import_summary(const Uuid& model) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    return summarize_model(*db_, model);
}

Result<Editor::ModelImportSummary> Editor::summarize_model(assets::AssetDatabase& db, const Uuid& model) {
    const assets::AssetRecord* rec = db.find(model);
    if (!rec || rec->kind != assets::AssetKind::Model)
        return make_error(ErrorCode::NotFound, "model asset " + model.to_string() + " not found");
    auto m = db.load_model(model, {});
    if (!m) return std::move(m).error();
    ModelImportSummary s;
    s.meshes = m->meshes.size();
    s.nodes = m->nodes.size();
    s.skins = m->skins.size();
    s.animations = m->animations.size();
    s.textures = m->textures.size();
    s.lights = m->lights.size();
    s.cameras = m->cameras.size();
    for (const auto& c : m->animations) {
        s.clip_names.push_back(c.name);
        s.clip_durations.push_back(c.duration);
    }
    for (const auto& mesh : m->meshes) {
        s.triangles += mesh.data.triangle_count();
        s.lod_levels = std::max(s.lod_levels, mesh.data.lods.size());
    }
    // Rest-pose bounds of the meshes where their nodes place them (unit scale lives on the nodes
    // for many FBX files, so vertex positions alone would hide a wrong scale).
    const auto world = assets::pose_world(*m, nullptr, 0.0f);
    math::Aabb box;
    std::vector<bool> placed(m->meshes.size(), false);
    for (std::size_t n = 0; n < m->nodes.size() && n < world.size(); ++n)
        for (const std::uint32_t mi : m->nodes[n].meshes) {
            if (mi >= m->meshes.size()) continue;
            placed[mi] = true;
            const auto& data = m->meshes[mi].data;
            const ModelSkinRef skin = skin_of(*m, m->nodes[n].skin);
            if (data.skinned() && skin.skin) {
                // Rest pose through the skin, as the renderer draws it: the import scale lives on
                // the root nodes, so the bind-space vertices alone would hide it.
                std::vector<math::Mat4> palette(skin.skin->joints.size());
                for (std::size_t j = 0; j < palette.size(); ++j) {
                    const std::uint32_t jn = skin.skin->joints[j];
                    palette[j] = (jn < world.size() ? world[jn] : math::Mat4{}) *
                                 (j < skin.skin->inverse_bind.size() ? skin.skin->inverse_bind[j] : math::Mat4{});
                }
                for (std::size_t vi = 0; vi < data.vertices.size(); ++vi) {
                    math::Vec3 p{};
                    const render::SkinVertex& sv = data.skin[vi];
                    for (int k = 0; k < 4; ++k)
                        if (sv.weights[k] > 0.0f && sv.joints[k] < palette.size())
                            p = p + palette[sv.joints[k]].transform_point(data.vertices[vi].position) * sv.weights[k];
                    box.expand(p);
                }
            } else {
                for (const auto& v : data.vertices) box.expand(data.skinned() ? v.position : world[n].transform_point(v.position));
            }
        }
    for (std::size_t mi = 0; mi < m->meshes.size(); ++mi)
        if (!placed[mi])
            for (const auto& v : m->meshes[mi].data.vertices) box.expand(v.position);
    if (box.min.x <= box.max.x) s.size = box.max - box.min;
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(db.cooked_path(model), ec);
    s.cooked_bytes = ec ? 0 : bytes;
    return s;
}

void Editor::poll_model_import_summary() {
    std::erase_if(retired_summary_jobs_, [](auto& f) { return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
    if (import_model_summary_ || import_model_.is_nil() || !db_) return;
    const auto finish = [&](Result<ModelImportSummary> r) {
        import_model_summary_ = r ? std::move(*r) : ModelImportSummary{};
        if (const auto* rec = db_->find(import_model_)) {
            const auto applied = assets::ModelImportSettings::from_json(rec->settings);
            import_model_file_clips_ = model_file_clips(*import_model_summary_, applied.clips);
        }
    };
    if (import_model_summary_job_.valid()) {
        if (import_model_summary_job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        finish(import_model_summary_job_.get());
        return;
    }
    // Without a queue (tests, packaged tools) the summary is read here, as before.
    if (!imports_ || !project_) {
        finish(model_import_summary(import_model_));
        return;
    }
    // A queued or running import of the model cooks it on a worker: reading it now would cook it
    // a second time (ADR-2608), so the summary waits for that import's result.
    if (import_model_waiting_ || import_pending_in_queue(import_model_)) return;
    // Loading a cooked character (and importing it, when its source changed outside Studio) takes
    // seconds; a private database on a worker keeps Studio's frames going meanwhile (ADR-2609).
    import_model_summary_job_ = std::async(std::launch::async, [root = project_->root(), id = import_model_]() -> Result<ModelImportSummary> {
        auto db = assets::AssetDatabase::open(root);
        if (!db) return std::move(db).error();
        return summarize_model(**db, id);
    });
}

std::vector<Editor::FileClip> Editor::model_file_clips(const ModelImportSummary& imported,
                                                       std::span<const assets::ClipImportSettings> applied) {
    std::set<std::string> results;
    for (const auto& e : applied)
        if (!e.skip) results.insert(e.name.empty() ? e.source : e.name);
    const auto imported_duration = [&](const std::string& n) -> float {
        for (std::size_t i = 0; i < imported.clip_names.size() && i < imported.clip_durations.size(); ++i)
            if (imported.clip_names[i] == n) return imported.clip_durations[i];
        return -1.0f;
    };
    std::vector<FileClip> out;
    std::set<std::string> seen;
    for (std::size_t i = 0; i < imported.clip_names.size(); ++i)
        if (!results.contains(imported.clip_names[i]) && seen.insert(imported.clip_names[i]).second)
            out.push_back({imported.clip_names[i], i < imported.clip_durations.size() ? imported.clip_durations[i] : -1.0f});
    for (const auto& e : applied) {
        if (!seen.insert(e.source).second) continue;
        float d = -1.0f;
        for (const auto& w : applied) // a whole-range entry was imported unchanged: its length is the file's
            if (w.source == e.source && !w.skip && w.start <= 0.0f && w.end < 0.0f) d = imported_duration(w.name.empty() ? w.source : w.name);
        out.push_back({e.source, d});
    }
    return out;
}

std::vector<std::string> Editor::clip_list_problems(std::span<const assets::ClipImportSettings> list,
                                                    std::span<const FileClip> file) {
    std::vector<std::string> out;
    std::set<std::string> names, listed;
    for (const auto& e : list)
        if (!e.skip) listed.insert(e.source);
    for (const auto& f : file) // clips the list leaves alone keep their names
        if (!listed.contains(f.name)) names.insert(f.name);
    for (const auto& e : list) {
        const auto f = std::find_if(file.begin(), file.end(), [&](const FileClip& c) { return c.name == e.source; });
        if (f == file.end()) {
            out.push_back(std::format("The file has no clip \"{}\"", e.source));
            continue;
        }
        if (e.skip) continue;
        const std::string name = e.name.empty() ? e.source : e.name;
        const float end = e.end < 0.0f ? f->duration : (f->duration >= 0.0f ? std::min(e.end, f->duration) : e.end);
        if (e.start < 0.0f) out.push_back(std::format("\"{}\" starts before 0 s", name));
        else if (f->duration >= 0.0f && e.start >= f->duration)
            out.push_back(std::format("\"{}\" starts after \"{}\" ends ({:.3g} s)", name, e.source, f->duration));
        else if (end >= 0.0f && !(end > e.start))
            out.push_back(std::format("\"{}\" ends ({:.3g} s) at or before it starts ({:.3g} s)", name, end, e.start));
        if (!names.insert(name).second) out.push_back(std::format("Two clips are called \"{}\"", name));
    }
    return out;
}

bool Editor::split_clip_entry(std::vector<assets::ClipImportSettings>& list, std::size_t index, std::span<const FileClip> file) {
    if (index >= list.size()) return false;
    assets::ClipImportSettings& e = list[index];
    float end = e.end;
    if (end < 0.0f) {
        const auto f = std::find_if(file.begin(), file.end(), [&](const FileClip& c) { return c.name == e.source; });
        if (f == file.end() || f->duration < 0.0f) return false;
        end = f->duration;
    }
    if (!(end > e.start)) return false;
    const float mid = 0.5f * (e.start + end);
    assets::ClipImportSettings second = e;
    second.start = mid;
    e.end = mid;
    const std::string base = e.name.empty() ? e.source : e.name;
    std::set<std::string> taken;
    for (const auto& c : list) taken.insert(c.name.empty() ? c.source : c.name);
    for (const auto& f : file) taken.insert(f.name);
    for (int n = 2;; ++n) {
        second.name = std::format("{} {}", base, n);
        if (!taken.contains(second.name)) break;
    }
    list.insert(list.begin() + static_cast<std::ptrdiff_t>(index) + 1, std::move(second));
    return true;
}

bool Editor::open_model_import_settings(const Uuid& model) {
    const assets::AssetRecord* rec = db_ ? db_->find(model) : nullptr;
    if (!rec || rec->kind != assets::AssetKind::Model || db_->packaged()) return false;
    import_model_ = model;
    import_model_edit_ = assets::ModelImportSettings::from_json(rec->settings);
    import_model_original_ = import_model_edit_;
    import_model_also_.clear();
    import_model_summary_.reset();
    if (import_model_summary_job_.valid()) retired_summary_jobs_.push_back(std::move(import_model_summary_job_));
    import_model_waiting_ = model_settings_pending(model);
    return true;
}

void Editor::draw_model_import_settings() {
    if (import_model_.is_nil()) return;
    const char* title = "Model Import Settings";
    if (!ImGui::IsPopupOpen(title)) ImGui::OpenPopup(title);
    if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    const auto* rec = db_ ? db_->find(import_model_) : nullptr;
    if (!rec) { // deleted or project closed while the dialog was open
        import_model_ = {};
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    ImGui::TextUnformatted(rec->path.c_str());
    if (project_) {
        // Saved presets (ADR-0605). Clips, skeleton migrations and correctives stay per model.
        static std::string preset_message;
        json::Value js = import_model_edit_.to_json();
        if (import_presets_ui::preset_row(project_->root(), "gltf", js, preset_message)) {
            auto next = assets::ModelImportSettings::from_json(js);
            next.clips = import_model_edit_.clips;
            next.skeleton_migrations = import_model_edit_.skeleton_migrations;
            next.correctives = import_model_edit_.correctives;
            import_model_edit_ = std::move(next);
        }
        ImGui::Separator();
    }
    poll_model_import_summary();
    if (!import_model_summary_) {
        ImGui::TextDisabled(import_model_waiting_ || import_pending_in_queue(import_model_) ? "Waiting for the import..."
                                                                                           : "Reading the imported model...");
    } else {
        const ModelImportSummary& s = *import_model_summary_;
        ImGui::TextDisabled("Imported: %zu meshes, %zu triangles, %zu LODs, %zu textures, %zu clips", s.meshes, s.triangles,
                            s.lod_levels, s.textures, s.animations);
        ImGui::TextDisabled("Size: %.2f x %.2f x %.2f m   Cooked: %.1f MB", s.size.x, s.size.y, s.size.z,
                            static_cast<double>(s.cooked_bytes) / (1024.0 * 1024.0));
        const float largest = std::max({s.size.x, s.size.y, s.size.z});
        if (s.meshes > 0 && (largest > 500.0f || (largest > 0.0f && largest < 0.01f)))
            ImGui::TextColored(ui::tokens::kWarning, "This looks %s; check Scale (FBX files in centimetres want 0.01).",
                               largest > 500.0f ? "very large" : "very small");
    }
    ImGui::Separator();
    auto& e = import_model_edit_;
    if (import_model_waiting_) {
        if (auto r = take_model_settings_result(import_model_); r) {
            import_model_waiting_ = false;
            import_model_summary_.reset();
            if (r->ok) {
                import_model_ = {};
                ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
                return;
            }
            import_model_error_ = r->error; // the dialog stays open with the edits kept
        }
    }
    if (import_model_waiting_) {
        ImGui::TextColored(ui::tokens::kInfo, "Re-importing in the background...");
        ImGui::SameLine();
        ImGui::TextDisabled("(Studio stays usable; placed copies update when it finishes)");
    } else if (!import_model_error_.empty()) {
        ImGui::TextColored(ui::tokens::kWarning, "Not applied: %s", import_model_error_.c_str());
    }
    // Clip and skeleton edits need the file's clips from the summary.
    ImGui::BeginDisabled(import_model_waiting_ || !import_model_summary_);
    ImGui::SeparatorText("Geometry");
    ImGui::InputFloat("Scale", &e.scale, 0.0f, 0.0f, "%.4g");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Multiplies the whole model. 0.01 turns centimetres into metres");
    ImGui::SameLine();
    if (ImGui::SmallButton("cm->m")) e.scale = 0.01f;
    ImGui::SameLine();
    if (ImGui::SmallButton("1")) e.scale = 1.0f;
    ImGui::Checkbox("Generate tangents", &e.generate_tangents);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("For normal maps, when the file has no tangents");
    ImGui::Checkbox("Optimise meshes", &e.optimize_meshes);
    ImGui::BeginDisabled(!e.optimize_meshes);
    int lods = static_cast<int>(e.lods);
    if (ImGui::SliderInt("LOD levels", &lods, 0, static_cast<int>(render::kMaxMeshLods) - 1)) e.lods = static_cast<std::uint32_t>(lods);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Coarser copies drawn at a distance; 0 = none");
    ImGui::SliderFloat("LOD error", &e.lod_error, 0.005f, 0.5f, "%.3f", ImGuiSliderFlags_Logarithmic);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Largest simplification error, relative to the mesh size");
    ImGui::Checkbox("Virtual geometry", &e.virtual_geometry);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Dense static meshes get a cluster hierarchy: detail is chosen per cluster for each view\n"
                          "instead of per mesh (skinned and morphing meshes keep their LODs)");
    ImGui::BeginDisabled(!e.virtual_geometry);
    int vg_min = static_cast<int>(e.virtual_geometry_min_triangles);
    if (ImGui::InputInt("Min triangles", &vg_min, 1024))
        e.virtual_geometry_min_triangles = static_cast<std::uint32_t>(std::clamp(vg_min, 0, 1 << 30));
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Smaller meshes keep plain LODs");
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::SeparatorText("Textures");
    ImGui::Checkbox("Import textures", &e.import_textures);
    ImGui::BeginDisabled(!e.import_textures);
    int max_size = static_cast<int>(e.max_texture_size);
    if (ImGui::InputInt("Max texture size", &max_size, 256))
        e.max_texture_size = static_cast<std::uint32_t>(std::clamp(max_size, 1, 16384));
    {
        const char* presets[] = {"none", "auto", "small", "bc7", "astc4x4", "astc6x6"};
        const char* labels[] = {"None (RGBA8)", "Auto (BC7 + ASTC 4x4)", "Small (BC1 + ASTC 6x6)", "Desktop only (BC7)",
                                "Mobile only (ASTC 4x4)", "Mobile small (ASTC 6x6)"};
        int current = -1;
        for (int i = 0; i < 6; ++i)
            if (e.texture_compression == presets[i]) current = i;
        if (ImGui::BeginCombo("GPU compression", current >= 0 ? labels[current] : e.texture_compression.c_str())) {
            for (int i = 0; i < 6; ++i)
                if (ImGui::Selectable(labels[i], i == current)) e.texture_compression = presets[i];
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Block-compressed copies of the model's textures; each device loads the first it supports");
    }
    ImGui::EndDisabled();
    {
        bool cutout = e.blend_as == "alpha_test";
        if (ImGui::Checkbox("Blended materials as cutout", &cutout)) e.blend_as = cutout ? "alpha_test" : "blend";
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("glTF BLEND / FBX transparency: off draws them blended (glass); on alpha-tests them at 0.5 (foliage)");
    }
    ImGui::SeparatorText("Scene");
    ImGui::Checkbox("Import lights", &e.import_lights);
    ImGui::SameLine();
    ImGui::Checkbox("Import cameras", &e.import_cameras);
    ImGui::BeginDisabled(!e.import_lights);
    ImGui::InputFloat("Light intensity scale", &e.light_intensity_scale, 0.0f, 0.0f, "%.6g");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("glTF lights are photometric: 1/683 (default) matches Blender's watts; 1 for unitless files");
    ImGui::EndDisabled();
    ImGui::SeparatorText("Animation");
    ImGui::Checkbox("Keyframe reduction", &e.keyframe_reduction);
    ImGui::BeginDisabled(!e.keyframe_reduction);
    ImGui::InputFloat("Rotation error (deg)", &e.keyframe_rotation_error, 0.0f, 0.0f, "%.3f");
    ImGui::EndDisabled();
    if (!e.skeleton_migrations.empty() || !e.correctives.empty())
        ImGui::TextDisabled("Kept: %zu skeleton migrations, %zu corrective shapes", e.skeleton_migrations.size(), e.correctives.size());
    draw_clip_list(e.clips, import_model_file_clips_);
    {
        // Other models that take the same changes (ADR-0576). Each keeps its own clips and shapes.
        std::vector<const assets::AssetRecord*> models;
        for (const auto& a : db_->records())
            if (a.kind == assets::AssetKind::Model && a.uuid != import_model_) models.push_back(&a);
        if (!models.empty()) {
            const std::string header = import_model_also_.empty()
                                           ? std::string("Also apply to other models")
                                           : std::format("Also apply to {} other model{}", import_model_also_.size(),
                                                         import_model_also_.size() == 1 ? "" : "s");
            if (!import_model_also_.empty()) ImGui::SetNextItemOpen(true, ImGuiCond_Appearing); // opened for a selection
            if (ImGui::CollapsingHeader((header + "###also").c_str())) {
                char filter[128];
                std::snprintf(filter, sizeof(filter), "%s", import_model_also_filter_.c_str());
                ImGui::SetNextItemWidth(220.0f);
                if (ImGui::InputTextWithHint("##alsofilter", "Filter by path", filter, sizeof(filter))) import_model_also_filter_ = filter;
                const auto matches = [&](const assets::AssetRecord& a) {
                    return import_model_also_filter_.empty() || a.path.find(import_model_also_filter_) != std::string::npos;
                };
                const auto chosen = [&](const Uuid& u) {
                    return std::find(import_model_also_.begin(), import_model_also_.end(), u) != import_model_also_.end();
                };
                ImGui::SameLine();
                if (ImGui::SmallButton("Same folder")) {
                    const std::string folder = fs::Path(rec->path).parent_path().generic_string();
                    for (const auto* a : models)
                        if (fs::Path(a->path).parent_path().generic_string() == folder && !chosen(a->uuid)) import_model_also_.push_back(a->uuid);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("All shown"))
                    for (const auto* a : models)
                        if (matches(*a) && !chosen(a->uuid)) import_model_also_.push_back(a->uuid);
                ImGui::SameLine();
                if (ImGui::SmallButton("None")) import_model_also_.clear();
                if (ImGui::BeginChild("##alsolist", {0.0f, 110.0f}, ImGuiChildFlags_Borders)) {
                    for (const auto* a : models) {
                        if (!matches(*a)) continue;
                        bool on = chosen(a->uuid);
                        if (ImGui::Checkbox((a->path + "##" + a->uuid.to_string()).c_str(), &on)) {
                            if (on) import_model_also_.push_back(a->uuid);
                            else std::erase(import_model_also_, a->uuid);
                        }
                    }
                }
                ImGui::EndChild();
                ImGui::TextDisabled("Only the fields changed here are copied; clip lists and corrective shapes stay per model.");
            }
        }
    }
    ImGui::EndDisabled();
    ImGui::Separator();
    const auto close = [&] {
        import_model_ = {};
        import_model_summary_.reset();
        if (import_model_summary_job_.valid()) retired_summary_jobs_.push_back(std::move(import_model_summary_job_));
        import_model_waiting_ = false;
        import_model_error_.clear();
        ImGui::CloseCurrentPopup();
    };
    if (import_model_waiting_) {
        // Hide leaves the import running (its result is reported); Cancel drops it, or stops it
        // if it has started (ADR-1143), and the previous settings come back.
        if (ImGui::Button("Hide")) close();
        ImGui::SameLine();
        if (ImGui::Button("Cancel import") && imports_ && !imports_->cancel(import_model_))
            notify("The import is already stopping or has finished.", false);
        ImGui::EndPopup();
        return;
    }
    if (ImGui::Button("Apply")) {
        import_model_error_.clear();
        const bool background = imports_ != nullptr;
        if (!import_model_also_.empty()) {
            std::string err;
            const std::size_t n = queue_model_import_changes(import_model_also_, import_model_original_, e, &err);
            if (!err.empty()) notify(err, true);
            if (n > 0) notify(std::format("Re-importing {} other model{} with the same changes", n, n == 1 ? "" : "s"));
        }
        if (auto st = queue_model_import_settings(import_model_, e); !st) {
            import_model_error_ = st.error().message;
            notify(st.error().message, true);
            import_model_summary_.reset(); // the dialog stays open on failure, with the settings kept
        } else if (background && model_settings_pending(import_model_)) {
            import_model_waiting_ = true;
        } else {
            close();
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Defaults")) {
        assets::ModelImportSettings d;
        d.skeleton_migrations = e.skeleton_migrations; // edits made in Studio's skeleton tools stay
        d.correctives = e.correctives;
        d.clips = e.clips; // so is the clip list; clear it in the Clips section
        e = d;
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) close();
    ImGui::EndPopup();
}

} // namespace gamut::editor
