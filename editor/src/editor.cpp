// SPDX-License-Identifier: Apache-2.0
// Editor core: projects, scenes, editing operations, undo, selection, play mode, rendering.
#include "gamut/gameui/localization.hpp"
#include "gamut/editor/character_save.hpp"
#include "gamut/player/bake_lighting.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/style.hpp"
#include "gamut/editor/editor.hpp"

#include "editor_client.hpp"
#include "widgets.hpp"

#include "gamut/assets/shipped_textures.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/platform/platform.hpp"
#include "gamut/render/device_class.hpp"
#include "gamut/runtime/physics_ground_probe.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/procgen/city.hpp"
#include "gamut/project/starter_materials.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/post_volume_outline.hpp"
#include "gamut/gameplay/spline.hpp"
#include "gamut/traffic/traffic.hpp"

#include <algorithm>
#include <utility>
#include <thread>
#include <iterator>
#include <cctype>
#include <chrono>
#include <format>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <cfloat>
#include <optional>
#include <unordered_set>

namespace gamut::editor {

using namespace scene;
namespace sfs = std::filesystem;

const char* viewport_view_name(ViewportView v) noexcept {
    switch (v) {
    case ViewportView::Perspective: return "Perspective";
    case ViewportView::Top: return "Top";
    case ViewportView::Bottom: return "Bottom";
    case ViewportView::Front: return "Front";
    case ViewportView::Back: return "Back";
    case ViewportView::Left: return "Left";
    case ViewportView::Right: return "Right";
    case ViewportView::Count: break;
    }
    return "Perspective";
}

math::Vec3 viewport_view_direction(ViewportView v) noexcept {
    switch (v) {
    case ViewportView::Top: return {0, -1, 0};
    case ViewportView::Bottom: return {0, 1, 0};
    case ViewportView::Front: return {0, 0, -1}; // looking down -Z from +Z, like the default camera
    case ViewportView::Back: return {0, 0, 1};
    case ViewportView::Left: return {1, 0, 0};   // from -X, looking towards +X
    case ViewportView::Right: return {-1, 0, 0};
    default: return {0, 0, 0};
    }
}

float EditorCamera::speed_scale() const noexcept {
    return std::ldexp(1.0f, std::clamp(speed, 1, kCameraSpeedSteps) - 4); // 2^(speed - 4)
}

render::Camera3D EditorCamera::camera3d() const {
    if (orthographic()) {
        // The eye sits far back along the view axis so the whole scene in front of the focus
        // point is visible; `distance` sets the zoom (world units across the view's height).
        const math::Vec3 dir = viewport_view_direction(view);
        constexpr float kBack = 1000.0f;
        const math::Vec3 up = std::fabs(dir.y) > 0.5f ? math::Vec3{0, 0, dir.y < 0 ? -1.0f : 1.0f} : math::Vec3{0, 1, 0};
        render::Camera3D c = render::Camera3D::look_at(target - dir * kBack, target, up);
        c.ortho_height = std::max(distance, 0.05f);
        c.z_near = 0.5f;
        c.z_far = kBack * 2.0f;
        return c;
    }
    const math::Vec3 offset{std::sin(yaw) * std::cos(pitch) * distance, -std::sin(pitch) * distance,
                            std::cos(yaw) * std::cos(pitch) * distance};
    render::Camera3D c = render::Camera3D::look_at(target + offset, target);
    c.z_near = std::max(0.05f, distance * 0.005f);
    c.z_far = std::max(500.0f, distance * 20.0f);
    return c;
}

render::Camera2D EditorCamera::camera2d(float viewport_height) const {
    render::Camera2D c = cam2d;
    c.pixels_per_unit = std::max(viewport_height, 1.0f) / std::max(view_height, 1e-3f);
    return c;
}

namespace {
fs::Path default_projects_dir() {
    const char* home = std::getenv("HOME");
#ifdef _WIN32
    if (!home) home = std::getenv("USERPROFILE");
#endif
    return fs::Path(home ? home : ".") / "Gamut Projects";
}
} // namespace

Result<std::unique_ptr<Editor>> Editor::create(render::GpuContext& gpu, ui::UiContext& ui, platform::Platform* platform,
                                               platform::Window* window, const EditorOptions& options) {
    std::unique_ptr<Editor> ed(new Editor(gpu, ui, platform, window));
    ed->options_ = options;
    ed->autosave_seconds_ = std::max(options.autosave_seconds, 0.0f);
    ed->crash_notice_ = options.previous_session_crashed;
    project::register_components();
    if (platform) {
        ed->input_ = std::make_unique<player::PlatformInput>(platform->input());
        ed->input_->set_clipboard_platform(platform);
    }
    ed->reset_simulation();
    ed->recent_ = std::make_unique<project::RecentProjects>(options.recent_file);
    ed->load_preferences();
    ed->register_console_vars();
    ed->log_sink_ = std::make_shared<log::RingSink>(4096);
    log::logger().add_sink(ed->log_sink_);
    {
        // Studio typography: Inter Medium body text, Inter Bold headings (falls back to the built-in font).
        ImGuiContext* previous = ImGui::GetCurrentContext();
        ImGui::SetCurrentContext(ui.imgui());
        kit::install_fonts();
        ed->base_style_ = ImGui::GetStyle(); // the theme at 100 %; set_ui_scale() rescales from it
        ImGui::SetCurrentContext(previous);
    }
    auto view = runtime::SceneView::create(gpu, rhi::Format::RGBA8_UNORM);
    if (!view) return std::move(view).error();
    ed->view_ = std::move(view).value();
    ed->scene_ = std::make_unique<Scene>();
    ed->new_location_ = (options.default_project_dir.empty() ? default_projects_dir() : options.default_project_dir).string();
    ed->update_title();
    return ed;
}

Editor::Editor(render::GpuContext& gpu, ui::UiContext& ui, platform::Platform* platform, platform::Window* window)
    : gpu_(gpu), ui_(ui), platform_(platform), window_(window) {}

Editor::~Editor() {
    collab_.reset(); // tells the others before the scene goes (ADR-2607)
    finish_startup(); // a normal quit is a finished start
    save_project_workspace(); // ADR-1211
    save_notification_history(); // ADR-1522
    if (check_future_.valid()) check_future_.wait();
    if (export_future_.valid()) export_future_.wait();
    if (bundle_future_.valid()) bundle_future_.wait();
    if (bake_future_.valid()) bake_future_.wait(); // the bake uses workers()
    if (character_save_ && character_save_->future.valid()) character_save_->future.wait(); // ADR-2664: its files finish
    for (auto& f : abandoned_bakes_) f.wait();     // cancelled bakes too (ADR-1217)
    if (find_future_.valid()) find_future_.wait();  // Find in Files (ADR-1307)
    for (auto& f : abandoned_finds_) f.wait();
    if (ref_view_job_.valid()) ref_view_job_.wait(); // Reference Viewer (ADR-1536)
    stop_editor_clients();
    if (play_server_) play_server_->shutdown(sim_.time().time); // tell joined players we are gone
    play_server_.reset();
    play_scripts_.reset(); // holds calls into play_plugins_
    play_plugins_.reset();
    editor_plugins_.reset();
    if (log_sink_) log::logger().remove_sink(log_sink_);
    thumbnails_.reset();
    release_template_previews();
    cache_.reset();
    if (viewport_tex_) gpu_.device().destroy(viewport_tex_);
    if (ui_tex_) gpu_.device().destroy(ui_tex_);
    ui_renderer_.reset();
}

void Editor::notify(std::string message, bool error) {
    if (error) GAMUT_LOG_ERROR("editor", "{}", message);
    else GAMUT_LOG_INFO("editor", "{}", message);
    status_line_ = message;
    status_time_ = 4.0;
    const auto now = std::chrono::system_clock::now();
    // A repeat of any row is grouped into it and moves to the end (ADR-1199, ADR-1446); search
    // from the newest, where repeats usually are.
    const auto same = std::find_if(notifications_.rbegin(), notifications_.rend(),
                                   [&](const Notification& n) { return n.error == error && n.text == message; });
    if (same != notifications_.rend()) {
        Notification row = std::move(*same);
        notifications_.erase(std::next(same).base());
        ++row.count;
        row.at = now;
        notifications_.push_back(std::move(row));
    } else {
        Notification row{message, error, now};
        row.first_at = now;
        notifications_.push_back(std::move(row));
        if (notifications_.size() > 200) notifications_.pop_front();
    }
    notifications_.back().earlier = false;
    if (!notifications_dirty_) notifications_save_in_ = 2.0f; // ADR-1522
    notifications_dirty_ = true;
    ++unread_notifications_;
    if (error) ++unread_notification_errors_;
    status_messages_.push_back(std::move(message));
    if (status_messages_.size() > 64) status_messages_.erase(status_messages_.begin());
}

void Editor::notify(std::string message, std::string action_label, std::function<void()> action, bool error) {
    std::vector<NotificationAction> actions;
    actions.push_back({std::move(action_label), std::move(action)});
    notify(std::move(message), std::move(actions), error);
}

void Editor::notify(std::string message, std::vector<NotificationAction> actions, bool error) {
    std::erase_if(actions, [](const NotificationAction& a) { return a.label.empty() || !a.run; });
    if (actions.size() > kMaxNotificationActions) actions.resize(kMaxNotificationActions);
    notify(std::move(message), error);
    if (!actions.empty()) notifications_.back().actions = std::move(actions);
}

void Editor::notify_file(std::string message, const fs::Path& file) {
    notify(std::move(message), "Show in Folder", [this, f = file.string()] {
        if (auto st = show_in_file_manager(f); !st.ok()) notify(st.error().message, true);
    });
    notifications_.back().file = file.string(); // restored with its button (ADR-1522)
}

bool Editor::run_notification_action(std::size_t from_newest, std::size_t button) {
    if (from_newest >= notifications_.size()) return false;
    const Notification& n = notifications_[notifications_.size() - 1 - from_newest];
    if (button >= n.actions.size()) return false;
    const auto action = n.actions[button].run; // the action may notify, which can move or drop this row
    action();
    return true;
}

void Editor::clear_notifications() noexcept {
    notifications_.clear();
    mark_notifications_read();
    notifications_dirty_ = true;
    notifications_save_in_ = 0.0f;
}

void Editor::update_title() {
    if (!window_) return;
    std::string title = "Gamut Editor";
    if (project_) {
        title = project_->settings().name + " - " + (scene_path_.empty() ? std::string("untitled scene") : scene_path_) +
                (dirty() ? " *" : "") + (safe_mode_ ? " - Safe Mode" : "") + " - Gamut Editor";
    }
    window_->set_title(title);
}

// ---- projects ------------------------------------------------------------------------------------

Status Editor::open_project(const fs::Path& path) {
    if (debug_stopped()) return Error{ErrorCode::Unsupported, "a script is stopped in the debugger"};
    auto p = project::Project::open(path);
    if (!p) return std::move(p).error();
    close_project();
    begin_startup(p->root());
    assets::RefreshReport report;
    auto db = assets::AssetDatabase::open(p->root(), &report);
    if (!db) return std::move(db).error();
    project_ = std::move(p).value();
    db_ = std::move(db).value();
    gameui::set_style_sheet_loader(gameui::style_sheet_directory_loader(db_->assets_dir())); // UI style sheets (ADR-2513)
    for (const auto& e : report.errors) notify("asset metadata: " + e, true);
    if (!safe_mode_) {
        // Textures and models cook in the background (ADR-0189); the viewport imports what it
        // needs right away on demand, and the queue swaps the rest in as it finishes.
        if (auto q = assets::ImportQueue::open(
                project_->root(), std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u)); q) {
            imports_ = std::move(q).value();
            (void)imports_->enqueue_all();
        } else {
            notify("background imports unavailable: " + q.error().message, true);
            const auto imported = db_->import_all();
            for (const auto& m : imported.messages) notify(m, imported.failed > 0);
        }
    }
    cache_ = std::make_unique<runtime::GpuAssetCache>(gpu_, db_.get());
    // Impostor bakes run on workers (ADR-0963); the meshes draw until a bake lands.
    cache_->set_background_bakes(&workers());
    // An asset whose stale import waits on the queue draws when the queue finishes it, rather
    // than being cooked by the frame that first needs it (ADR-2611). Up-to-date assets still in
    // the queue (every asset is listed at open) load at once.
    cache_->set_load_gate([this](const Uuid& id) {
        if (!db_ || !import_pending_in_queue(id)) return false;
        const auto fresh = db_->is_up_to_date(id);
        return fresh && !*fresh;
    });
    if (safe_mode_) {
        // no thumbnails: they render every model, material and prefab
    } else if (auto thumbs = ThumbnailCache::create(gpu_); thumbs) {
        thumbnails_ = std::move(thumbs).value();
    } else {
        notify("asset thumbnails unavailable: " + thumbs.error().message, true);
    }
    hot_reload_ = std::make_unique<runtime::AssetHotReloader>(*db_);
    // A settings change queued for the background import queue writes the .meta first; without
    // this the scan would see it and cook the asset again on the main thread (ADR-2608).
    // During the frame loop's scan, sources edited outside Studio go to the queue too (ADR-2612):
    // the watcher never cooks on the main thread; poll_imports applies the result as a hot reload.
    hot_reload_->set_skip_import([this](const assets::AssetRecord& rec) {
        if (import_pending_in_queue(rec.uuid)) return true;
        if (!watch_through_queue_ || !imports_ || imports_->enqueue({assets::ImportRequest{rec.uuid, {}}}) == 0) return false;
        watcher_imports_[rec.uuid] = rec.path;
        return true;
    });
    edit_sprites_ = std::make_unique<animation::AnimationSystem>(
        animation::AnimationSettings{.sheets = assets::sprite_sheet_provider(*db_)});
    tilemaps_ = std::make_unique<tilemap::TilemapSystem>(assets::tileset_provider(*db_));
    terrains_ = std::make_unique<terrain::TerrainSystem>(assets::terrain_provider(*db_));
    procedural_graphs_ = std::make_unique<procgen::ProceduralGraphSystem>(procedural_graph_settings());
    if (!safe_mode_) {
        script::HostOptions so;
        so.assets_root = db_->assets_dir();
        so.script_api = project_->settings().script_api;
        so.cvars = &edit_cvars_; // a script's cvar.add stays out of the process (ADR-1707)
        if (auto host = script::ScriptHost::create(so)) edit_scripts_ = std::move(host).value();
        else notify("scripting unavailable: " + host.error().message, true);
    }
    reload_plugins(); // editor-target native plugins (ADR-0192); skipped in safe mode
    recent_->add(project_->root());
    (void)recent_->save();
    const std::string startup = project_->settings().startup_scene;
    if (safe_mode_) {
        new_scene(); // open scenes from the Assets panel; the startup scene may be what fails
    } else if (auto st = open_scene(startup); !st.ok()) {
        notify("could not open startup scene '" + startup + "': " + st.error().message, true);
        new_scene();
    }
    camera_ = EditorCamera{};
    texture_preview_ = project_->settings().preview_textures;
    if (auto st = apply_texture_preview(); !st) notify("texture preview unavailable: " + st.error().message, true);
    quality_auto_ = project_->settings().render_quality == "auto";
    quality_ = quality_auto_ ? auto_quality_tier()
                             : render::parse_quality_tier(project_->settings().render_quality).value_or(render::QualityTier::High);
    apply_quality();
    notify("Opened project " + project_->settings().name);
    // First projects open with the Getting Started checklist until it is finished or hidden.
    if (!guide_dismissed_ && guide_done_count() < static_cast<std::size_t>(GuideStep::Count)) show_getting_started_ = true;
    guide_seen_revision_ = undo_.revision();
    problems_.reset();
    problems_error_.clear();
    test_problems_.clear();
    if (safe_mode_) notify("Safe mode: " + safe_mode_reason_, true);
    else check_project();
    if (!safe_mode_) // prefabs with unsaved edits a crash left behind (ADR-1428)
        for (const std::string& prefab : prefab_autosaves())
            if (const assets::AssetRecord* rec = db_ ? db_->find_path(prefab) : nullptr) {
                const Uuid id = rec->uuid;
                notify("Unsaved changes to the prefab " + prefab + " were autosaved", "Open", [this, id] {
                    if (auto st = open_prefab(id); !st) notify(st.error().message, true);
                });
            }
    load_breakpoints();
    load_play_settings(); // Play > Language and Time Scale (ADR-1059)
    load_extra_viewports(); // Viewport 2-4 and Quad View (ADR-1065)
    load_notification_history(); // ADR-1522
    (void)load_project_workspace(); // panels and docking of this project (ADR-1211)
    update_title();
    return {};
}

Status Editor::create_project(const fs::Path& directory, std::string_view name, std::string_view template_id,
                              const project::TemplateOptions& options) {
    auto p = project::Project::create(directory, name, template_id, options);
    if (!p) return std::move(p).error();
    // 3D templates ship with baked static lighting and light probes (ADR-0134); a failed bake
    // only costs the baked look, so the project still opens.
    // On the worker threads (ADR-1484): single-threaded it took minutes in Debug builds.
    if (auto baked = player::bake_template_lighting(*p, &workers()); !baked)
        GAMUT_LOG_WARN("editor", "baking the template's lighting failed: {}", baked.error().message);
    return open_project(directory);
}

void Editor::close_project() {
    if (debug_stopped()) return; // the stopped script still uses the project; Stop the game first
    save_project_workspace(); // ADR-1211
    // The history belongs to the project (ADR-1522): written now, and the next project starts
    // from its own.
    save_notification_history();
    notifications_.clear();
    mark_notifications_read();
    notifications_dirty_ = false;
    if (pending_action_ == Pending::OpenScene) pending_action_ = Pending::None; // its scene goes with the project
    pending_scene_.clear();
    recent_scenes_.clear();
    recent_scenes_dirty_ = false;
    if (bake_future_.valid()) { // a bake of this project's scene is useless once it is closed
        bake_future_.wait();
        bake_future_ = {};
    }
    finish_startup();
    safe_mode_ = false;
    safe_mode_card_hidden_ = false;
    safe_mode_reason_.clear();
    check_again_ = false;
    if (check_future_.valid()) check_future_.wait(); // the check reads this project's files
    if (export_future_.valid()) export_future_.wait();
    export_future_ = {};
    export_report_.reset();
    export_error_.clear();
    export_output_.clear();
    export_name_.clear();
    check_future_ = {};
    problems_.reset();
    problems_error_.clear();
    test_problems_.clear();
    stop();
    script_editor_.reset(); // Script Editor tabs belong to this project (ADR-0978)
    string_columns_.clear(); // String Tables (ADR-0562): history belongs to this project's files
    string_keys_.clear();
    string_undo_.clear();
    string_redo_.clear();
    string_tables_loaded_ = false;
    string_edit_key_.clear();
    // Queued model settings (ADR-0575): the .meta keeps the new settings, so the next open
    // re-imports with them.
    pending_model_settings_.clear();
    model_settings_results_.clear();
    import_model_waiting_ = false;
    import_model_error_.clear();
    import_model_summary_.reset();
    if (import_model_summary_job_.valid()) retired_summary_jobs_.push_back(std::move(import_model_summary_job_));
    unload_plugins();
    plugin_manifests_.clear();
    plugin_watcher_.reset();
    plugin_issues_.clear();
    play_plugin_statuses_.clear();
    close_sequence();
    gizmo_cancel();
    selection_.clear();
    tile_stroke_ = {};
    tile_hover_.reset();
    terrain_stroke_ = {};
    terrain_hover_.reset();
    dirty_terrains_.clear();
    undo_.clear();
    imports_.reset(); // drops queued imports, waits for a running one
    import_batch_ = {};
    hot_reload_.reset();
    thumbnails_.reset();
    cache_.reset();
    edit_scripts_.reset();
    graph_asset_ = {};
    graph_path_.clear();
    graph_ = {};
    graph_diags_.clear();
    graph_undo_.clear();
    clear_material_history();
    graph_redo_.clear();
    graph_dirty_ = false;
    show_graph_editor_ = false;
    graph_heat_.clear();
    graph_hits_seen_.clear();
    graph_error_.reset();
    graph_live_ = false;
    end_animation_preview();
    end_ik_posing();
    close_controller();
    edit_sprites_.reset();
    tilemaps_.reset();
    terrains_.reset();
    audio_.reset(); // clips resolve against the project's assets
    audio_failed_ = false;
    db_.reset();
    gameui::set_style_sheet_loader({});
    recovery_.reset();
    autosave_written_ = false;
    project_.reset();
    prefab_stage_.reset(); // prefab mode (ADR-0577) belongs to the project being closed
    prefab_close_prompt_ = false;
    scene_ = std::make_unique<Scene>();
    scene_path_.clear();
    update_title();
}

Status Editor::reimport_assets() {
    if (!db_) return {};
    const auto refresh = db_->refresh();
    for (const auto& e : refresh.errors) notify("asset metadata: " + e, true);
    if (imports_) {
        const std::size_t n = imports_->enqueue_all();
        if (n > 0) notify(std::format("Reimporting {} asset{} in the background", n, n == 1 ? "" : "s"));
        return {};
    }
    const auto report = db_->import_all();
    for (const auto& m : report.messages) notify(m, report.failed > 0);
    if (report.imported > 0) {
        cache_->clear();
        if (thumbnails_) thumbnails_->clear();
    }
    notify(std::to_string(report.imported) + " imported, " + std::to_string(report.up_to_date) + " up to date, " +
               std::to_string(report.failed) + " failed",
           report.failed > 0);
    return {};
}

std::size_t Editor::check_asset_changes() {
    if (!hot_reload_) return 0;
    const auto changes = hot_reload_->check();
    if (changes.empty()) return 0;
    return apply_asset_changes(changes);
}

std::size_t Editor::poll_asset_changes() {
    watch_through_queue_ = true;
    const std::size_t n = check_asset_changes();
    watch_through_queue_ = false;
    return n;
}

std::size_t Editor::apply_asset_changes(const runtime::HotReloadReport& changes) {
    // Atlases packed from a changed image are re-packed; their new PNG reloads on the next check.
    {
        std::vector<Uuid> repack;
        for (const Uuid& t : changes.reimported)
            for (const Uuid& s : atlases_using(t))
                if (std::find(repack.begin(), repack.end(), s) == repack.end()) repack.push_back(s);
        for (const Uuid& s : repack)
            if (auto st = repack_sprite_atlas(s); !st) notify("Atlas re-pack failed: " + st.error().message, true);
    }
    if (thumbnails_) {
        // Previews depend on textures, models, materials and shaders; re-render them all when any
        // of those changed (spread over frames), otherwise only the changed prefabs.
        if (!changes.reimported.empty() || !changes.materials.empty() || !changes.shaders.empty() ||
            !changes.sprite_sheets.empty() || !changes.tilesets.empty())
            thumbnails_->clear();
        for (const auto& p : changes.prefabs)
            if (const auto* rec = db_ ? db_->find_path(p) : nullptr) thumbnails_->invalidate(rec->uuid);
    }
    if (shipped_ && (!changes.materials.empty() || !changes.reimported.empty())) {
        // A material's filter decides whether its textures ship compressed; reload them all.
        shipped_->rescan(*db_);
        if (cache_) cache_->clear();
    }
    if (!changes.grooms.empty()) hair_cache_.valid = false; // the Hair panel's cost reads the file
    if (!changes.procedural_graphs.empty() && procedural_graphs_) procedural_graphs_->reload(); // ADR-2686
    if (procedural_graphs_) procedural_graphs_->assets_changed(changes.prefabs);                // ADR-2702
    runtime::AssetHotReloader::apply(changes, cache_.get(), play_animation_.get(), tilemaps_.get(), terrains_.get(),
                                     play_physics_.get());
    for (const auto& uuid : changes.reimported) collider_meshes_.invalidate(uuid);
    if (edit_sprites_) edit_sprites_->clear_sheets();
    if (edit_animation_) { // the edit-mode preview follows model and controller edits
        edit_animation_->clear_cache();
        if (!changes.anim_controllers.empty()) edit_animation_->reload_controllers();
    }
    if (audio_)
        for (const auto& clip : changes.audio) (void)audio_->reload_clip(clip);
    for (const auto& p : changes.reimported_paths) notify("Reloaded " + p);
    for (const auto& f : changes.failed) notify("Reload failed, keeping the previous version: " + f, true);
    for (const auto& a : changes.audio) notify("Reloaded audio " + a);
    for (const auto& t : changes.behavior_trees) {
        if (play_ai_) play_ai_->reload(t);
        notify("Reloaded behaviour tree " + t);
    }
    if (!changes.string_tables.empty()) {
        if (play_scripts_) (void)play_scripts_->reload_localization();
        if (show_string_tables_) reload_string_tables(); // edited outside the window (ADR-0562)
        for (const auto& t : changes.string_tables) notify("Reloaded string table " + t);
    }
    for (const auto& q : changes.sequences) {
        if (play_sequencer_) play_sequencer_->reload(q);
        sequence_changed_on_disk(q);
    }
    for (const auto& c : changes.anim_controllers) notify("Reloaded animation controller " + c);
    for (const auto& m : changes.materials) {
        if (const auto it = written_materials_.find(m); it != written_materials_.end() && db_)
            if (const auto* rec = db_->find_path(m))
                if (auto text = fs::read_text(db_->source_path(*rec)); text && fnv1a64(*text) == it->second) continue; // our own save
        notify("Reloaded material " + m);
        // Edited outside the editor: the open material (or one of its parents) changed. Its own
        // file changing ends its undo history, so undo cannot overwrite the outside edit (ADR-0514).
        if (db_ && !material_editing_.is_nil())
            if (const auto* open_rec = db_->find(material_editing_); open_rec && open_rec->path == m) {
                if (material_can_undo() || material_can_redo())
                    notify("Material Editor undo history cleared: " + m + " changed outside Studio");
                material_undo_.clear();
                material_redo_.clear();
            }
        forget_parked_material(m); // a parked history must not overwrite the outside edit either
        if (show_material_editor_ && db_ && !material_editing_.is_nil() && !material_dirty_)
            if (auto fresh = db_->resolve_material(material_editing_); fresh) {
                material_edit_ = *fresh;
                material_saved_ = *fresh;
            }
    }
    for (const auto& sh : changes.shaders) {
        // Report compile errors right away (the viewport falls back to built-in PBR meanwhile).
        const assets::AssetRecord* rec = db_ ? db_->find_path(sh) : nullptr;
        if (rec && cache_) {
            const Uuid id = rec->uuid;
            if (auto c = cache_->surface_shader(id); !c) notify("Shader " + sh + ": " + c.error().message, true);
            else notify("Reloaded shader " + sh);
        }
    }
    for (const auto& p : changes.prefabs) {
        if (play_scripts_) play_scripts_->forget_prefabs();
        prefab_levels_cache_.time = -1.0;
        const assets::AssetRecord* rec = db_ ? db_->find_path(p) : nullptr;
        if (!rec) continue;
        if (auto text = fs::read_text(db_->source_path(*rec)); text) {
            const auto it = written_prefabs_.find(p);
            if (it != written_prefabs_.end() && it->second == fnv1a64(*text)) continue; // our own save
        }
        if (play_state_ != PlayState::Editing) {
            notify("Prefab " + p + " changed; stop playing to update its instances");
            continue;
        }
        if (auto n = update_prefab_instances(rec->uuid); !n) notify("Prefab " + p + ": " + n.error().message, true);
        else notify(std::format("Reloaded prefab {} ({} instance{} updated)", p, *n, *n == 1 ? "" : "s"));
    }
    for (const auto& r : changes.restart_needed) {
        // Scenes are the editor's own files (saved from here, reopened with File > Open Scene).
        if (assets::kind_for_extension(fs::Path(r).extension().string()) == assets::AssetKind::Scene) continue;
        notify(r + " changed; reopen the project or restart the game to see it");
    }
    return changes.reimported.size() + changes.audio.size() + changes.prefabs.size() + changes.materials.size() + changes.shaders.size() + changes.sprite_sheets.size() + changes.tilesets.size() + changes.terrains.size();
}

// ---- scenes ------------------------------------------------------------------------------------

void Editor::set_scene(std::unique_ptr<Scene> s, std::string path) {
    collab_leave(); // the shared scene is going away (ADR-2607)
    stop();
    prefab_stage_.reset(); // a scene replaced wholesale (recovery, project close) ends prefab mode
    prefab_close_prompt_ = false;
    end_sequence_preview(); // restores the outgoing scene before it goes away
    end_animation_preview();
    end_ik_posing();
    gizmo_cancel();
    scene_ = std::move(s);
    scene_path_ = std::move(path);
    selection_.clear();
    undo_.clear();
    undo_.mark_saved();
    pending_before_.clear();
    pending_dirty_ = false;
    if (scene_ && runtime::scene_view_mode(*scene_) == runtime::ViewMode::TwoD) {
        if (auto c = runtime::scene_camera_2d(*scene_, 1000.0f)) {
            camera_.cam2d = *c;
            camera_.view_height = 1000.0f / std::max(c->pixels_per_unit, 1e-3f);
            camera_.cam2d.zoom = 1.0f;
        }
    }
    update_title();
}

Status Editor::open_scene(std::string_view rel) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (prefab_stage_) return make_error(ErrorCode::InvalidArgument, "go back to the scene (prefab mode) before opening another");
    auto path = project_->resolve(rel);
    if (!path) return std::move(path).error();
    auto s = std::make_unique<Scene>();
    GAMUT_TRY_STATUS(s->load_file(*path));
    set_scene(std::move(s), std::string(rel));
    note_recent_scene(scene_path_);
    check_recovery();
    return {};
}

bool Editor::request_open_scene(std::string path) {
    if (dirty() && play_state_ == PlayState::Editing) {
        pending_scene_ = std::move(path);
        pending_action_ = Pending::OpenScene;
        return true;
    }
    if (auto st = open_scene(path); !st.ok()) notify(st.error().message, true);
    return false;
}

Status Editor::save_scene() {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (prefab_stage_) return save_prefab(); // prefab mode (ADR-0577): Ctrl+S writes the prefab
    if (scene_path_.empty()) return make_error(ErrorCode::InvalidArgument, "scene has no path; use Save As");
    auto path = project_->resolve(scene_path_);
    if (!path) return std::move(path).error();
    std::error_code ec;
    sfs::create_directories(path->parent_path(), ec);
    end_sequence_preview(); // never save previewed transforms
    end_animation_preview();
    end_ik_posing();
    GAMUT_TRY_STATUS(save_terrains());
    GAMUT_TRY_STATUS(scene_->save_file(*path));
    undo_.mark_saved();
    if (autosave_written_) remove_autosave(autosave_scene_); // e.g. the untitled copy after Save As
    remove_autosave(scene_path_);
    autosave_written_ = false;
    update_title();
    notify("Saved " + scene_path_);
    note_recent_scene(scene_path_);
    complete_guide_step(GuideStep::Save);
    if (!safe_mode_) check_project();
    return {};
}

Status Editor::save_scene_as(std::string_view rel) {
    if (prefab_stage_) return make_error(ErrorCode::InvalidArgument, "go back to the scene to save it under another name");
    std::string r(rel);
    if (!r.ends_with(project::kSceneExtension)) r += project::kSceneExtension;
    auto clean = fs::sanitize_relative(r);
    if (!clean) return std::move(clean).error();
    scene_path_ = *clean;
    return save_scene();
}

void Editor::new_scene() {
    if (prefab_stage_) {
        notify("Go back to the scene (prefab mode) before starting a new one.", true);
        return;
    }
    auto s = std::make_unique<Scene>();
    project::TemplateOptions bare;
    bare.character = std::string(project::kNoCharacter); // stripped below anyway
    (void)project::build_template_scene("3d", *s, bare);
    // A new scene starts with camera + sun, plus the template's Environment (HDR sky, exposure,
    // fog, AO) when this project has the starter sky: the sun is calibrated against that sky's
    // exposure (ADR-0237), so without it lit surfaces would be 5/3 as bright as calibrated (ADR-0242).
    const bool hdr_sky = db_ && db_->find(project::starter_sky_uuid()) != nullptr;
    std::vector<Entity> remove;
    for (const Entity e : s->roots()) {
        if (s->world().has<gameplay::EnvironmentComponent>(e)) {
            if (!hdr_sky) remove.push_back(e);
        } else if (!s->world().has<CameraComponent>(e) && !s->world().has<LightComponent>(e)) remove.push_back(e);
        else if (auto* l = s->world().get<LightComponent>(e); l && l->type != LightComponent::Type::Directional) remove.push_back(e);
        else if (l && !hdr_sky) l->intensity = LightComponent{}.intensity; // analytic sky: default sun
    }
    for (const Entity e : remove) s->destroy(e);
    s->world().each<gameplay::EnvironmentComponent>([](Entity, gameplay::EnvironmentComponent& env) { env.lightmap.clear(); });
    // Only the camera and sun themselves: the template's camera script and behaviours belong to
    // the template's files, which this project may not have.
    for (const Entity e : s->roots()) {
        s->world().remove<script::ScriptComponent>(e);
        for (const Entity c : s->children(e)) s->destroy(c);
    }
    s->name = "New Scene";
    set_scene(std::move(s), "");
    check_recovery();
}

// ---- editing -------------------------------------------------------------------------------------

void Editor::record_edit(std::string label, std::vector<EntityState> before) {
    if (play_state_ != PlayState::Editing) return; // play-mode tweaks are discarded on stop
    std::vector<Uuid> ids;
    for (const auto& s : before) ids.push_back(s.uuid);
    SceneCommand c{std::move(label), std::move(before), capture(*scene_, ids)};
    undo_.push(std::move(c));
    update_title();
}

Entity Editor::create_entity(Primitive kind, Entity parent) {
    Scene& s = active_scene();
    static constexpr const char* kNames[] = {"Entity", "Cube", "Sphere", "Plane", "Cylinder", "Camera",
                                             "Directional Light", "Point Light", "Spot Light", "Sprite", "Decal", "2D Light",
                                             "Fog Volume", "Area Light"};
    static_assert(std::size(kNames) == static_cast<std::size_t>(Primitive::AreaLight) + 1, "one name per Primitive");
    const Entity e = s.create(kNames[static_cast<int>(kind)], parent);
    auto& w = s.world();
    // Place new objects in front of the editor camera focus.
    if (parent.is_null()) w.get<Transform>(e)->position = runtime::scene_view_mode(s) == runtime::ViewMode::TwoD
                                                             ? math::Vec3{camera_.cam2d.position.x, camera_.cam2d.position.y, 0}
                                                             : camera_.target;
    const auto mesh = [&](const char* prim) {
        auto& m = w.add<MeshRendererComponent>(e);
        m.primitive = prim;
        m.base_color = {0.8f, 0.8f, 0.8f, 1};
    };
    switch (kind) {
    case Primitive::Empty: break;
    case Primitive::Cube: mesh("cube"); break;
    case Primitive::Sphere: mesh("sphere"); break;
    case Primitive::Plane: mesh("plane"); w.get<Transform>(e)->scale = {5, 1, 5}; break;
    case Primitive::Cylinder: mesh("cylinder"); break;
    case Primitive::Camera: w.add<CameraComponent>(e).primary = false; break;
    case Primitive::DirectionalLight: {
        w.add<LightComponent>(e).type = LightComponent::Type::Directional;
        w.get<Transform>(e)->rotation = math::Quat::euler(math::radians(-50.0f), math::radians(30.0f), 0);
        break;
    }
    case Primitive::PointLight: {
        auto& l = w.add<LightComponent>(e);
        l.type = LightComponent::Type::Point;
        l.intensity = 10.0f;
        w.get<Transform>(e)->position.y += 1.5f;
        break;
    }
    case Primitive::SpotLight: {
        auto& l = w.add<LightComponent>(e);
        l.type = LightComponent::Type::Spot;
        l.intensity = 20.0f;
        w.get<Transform>(e)->position.y += 3.0f;
        w.get<Transform>(e)->rotation = math::Quat::euler(math::radians(-90.0f), 0, 0); // points down
        break;
    }
    case Primitive::AreaLight: {
        // A 2 x 1 m panel 3 m up facing down, like a ceiling light or softbox.
        auto& l = w.add<LightComponent>(e);
        l.type = LightComponent::Type::Area;
        l.intensity = 20.0f;
        l.width = 2.0f;
        l.height = 1.0f;
        w.get<Transform>(e)->position.y += 3.0f;
        w.get<Transform>(e)->rotation = math::Quat::euler(math::radians(-90.0f), 0, 0);
        break;
    }
    case Primitive::Sprite: w.add<SpriteComponent>(e); break;
    case Primitive::Decal: {
        // Projects straight down onto the ground below the focus point.
        w.add<gameplay::DecalComponent>(e).size = {1.0f, 1.0f, 1.0f};
        w.get<Transform>(e)->rotation = math::Quat::euler(math::radians(-90.0f), 0, 0);
        break;
    }
    case Primitive::Light2D: w.add<gameplay::Light2DComponent>(e); break;
    case Primitive::FogVolume: w.add<gameplay::FogVolumeComponent>(e); break;
    }
    s.update_transforms();
    const Uuid id = s.uuid(e);
    if (play_state_ == PlayState::Editing) {
        auto after = capture(*scene_, {id});
        undo_.push({std::string("Create ") + kNames[static_cast<int>(kind)], absent(after), std::move(after)});
        update_title();
    }
    selection_ = {id};
    return e;
}

Entity Editor::create_traffic_road() {
    Scene& s = active_scene();
    auto& w = s.world();
    traffic::register_components();
    // The network: the selection's own or an ancestor's, else the scene's first, else a new one.
    Entity net{};
    if (!selection_.empty())
        for (Entity e = s.find(selection_.front()); !e.is_null() && net.is_null(); e = s.parent(e))
            if (w.get<traffic::TrafficNetworkComponent>(e)) net = e;
    if (net.is_null())
        w.each<traffic::TrafficNetworkComponent>([&](Entity e, const traffic::TrafficNetworkComponent&) {
            if (net.is_null()) net = e;
        });
    std::vector<Uuid> created;
    if (net.is_null()) {
        net = s.create("Traffic Network");
        w.get<Transform>(net)->position = camera_.target;
        w.add<traffic::TrafficNetworkComponent>(net);
        created.push_back(s.uuid(net));
    }
    const Entity road = s.create("Road", net);
    // Placed at the camera focus, in the network's space, heading away from the camera.
    s.update_transforms();
    const math::Mat4 to_net = math::inverse(s.world_matrix(net));
    math::Vec3 ahead = camera_.target - camera_.camera3d().position;
    ahead.y = 0;
    const float len = math::length(ahead);
    ahead = len > 1e-3f ? ahead * (1.0f / len) : math::Vec3{0, 0, -1};
    gameplay::SplineComponent sp;
    sp.points.clear();
    for (const float d : {-40.0f, 0.0f, 40.0f}) {
        math::Vec3 p = to_net.transform_point(camera_.target + ahead * d);
        p.y = 0;
        sp.points.push_back(p);
    }
    w.add<gameplay::SplineComponent>(road, sp);
    w.add<traffic::TrafficRoadComponent>(road);
    s.update_transforms();
    created.push_back(s.uuid(road));
    if (play_state_ == PlayState::Editing) {
        auto after = capture(*scene_, created);
        undo_.push({"Create Traffic Road", absent(after), std::move(after)});
        update_title();
    }
    selection_ = {s.uuid(road)};
    return road;
}

void Editor::prune_selection() {
    Scene& s = active_scene();
    std::erase_if(selection_, [&](const Uuid& u) { return s.find(u).is_null(); });
}

void Editor::delete_selected() {
    prune_selection();
    if (selection_.empty()) return;
    Scene& s = active_scene();
    // Only delete top-most selected entities (children go with their parents).
    std::vector<Uuid> roots;
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        bool covered = false;
        for (const Uuid& v : selection_)
            if (v != u && s.is_descendant(e, s.find(v))) covered = true;
        if (!covered) roots.push_back(u);
    }
    // Deleting a prefab part records it on its instance (ADR-0478) so updating the instance does
    // not bring it back: the instance roots change too, so they are part of the undo step (first,
    // so undo restores them before the deleted parts under them).
    const bool editing = play_state_ == PlayState::Editing;
    std::vector<Uuid> owners;
    if (editing)
        for (const Uuid& u : roots) {
            const Entity e = s.find(u);
            const Entity owner = scene::instance_root(s, e);
            if (owner.is_null() || owner == e || !s.world().has<PrefabPart>(e)) continue;
            bool deleted = false;
            for (const Uuid& v : roots) deleted = deleted || s.is_descendant(owner, s.find(v)) || owner == s.find(v);
            if (!deleted && std::find(owners.begin(), owners.end(), s.uuid(owner)) == owners.end()) owners.push_back(s.uuid(owner));
        }
    auto before = capture(s, owners);
    auto deleted = capture_subtrees(s, roots);
    before.insert(before.end(), deleted.begin(), deleted.end());
    for (const Uuid& u : roots)
        if (const Entity e = s.find(u); !e.is_null()) {
            if (editing) (void)scene::mark_removed(s, e);
            s.destroy(e);
        }
    if (editing) {
        auto after = capture(s, owners);
        auto gone = absent(deleted);
        after.insert(after.end(), gone.begin(), gone.end());
        undo_.push({roots.size() == 1 ? "Delete entity" : "Delete entities", std::move(before), std::move(after)});
        update_title();
        if (!owners.empty()) prefab_levels_cache_.time = -1.0;
    }
    selection_.clear();
}

std::string next_copy_name(std::string_view name, const std::function<bool(std::string_view)>& taken) {
    // "Crate_01" -> "Crate_02" (digits keep their width), "Lamp (1)" -> "Lamp (2)", else "Lamp (1)".
    std::string stem(name);
    long long n = 0;
    std::size_t width = 0;
    bool paren = false;
    if (name.size() >= 3 && name.back() == ')') {
        const std::size_t open = name.rfind('(');
        const std::string_view digits = open == std::string_view::npos ? std::string_view{} : name.substr(open + 1, name.size() - open - 2);
        if (!digits.empty() && digits.size() < 10 && std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; })) {
            paren = true;
            n = std::stoll(std::string(digits));
            stem = std::string(name.substr(0, open));
        }
    }
    if (!paren) {
        std::size_t i = name.size();
        while (i > 0 && name[i - 1] >= '0' && name[i - 1] <= '9') --i;
        if (i < name.size() && name.size() - i < 10) {
            width = name.size() - i;
            n = std::stoll(std::string(name.substr(i)));
            stem = std::string(name.substr(0, i));
        } else {
            paren = true; // no number yet: Unity's "Name (1)"
            stem = std::string(name) + " ";
        }
    }
    for (int guard = 0; guard < 100000; ++guard) {
        ++n;
        std::string digits = std::to_string(n);
        if (digits.size() < width) digits.insert(0, width - digits.size(), '0');
        std::string candidate = paren ? stem + "(" + digits + ")" : stem + digits;
        if (!taken(candidate)) return candidate;
    }
    return std::string(name);
}

void Editor::duplicate_selected() {
    prune_selection();
    if (selection_.empty()) return;
    Scene& s = active_scene();
    // Repeat duplicate (ADR-1255): when the selection is exactly the copies the last
    // Duplicate made and each was moved by the same local offset, the new copies get that offset
    // too, so Ctrl+D, move, Ctrl+D, Ctrl+D... lays out a row.
    math::Vec3 step{};
    bool repeat = selection_ == dup_copies_ && dup_sources_.size() == dup_copies_.size();
    for (std::size_t i = 0; repeat && i < dup_copies_.size(); ++i) {
        const Entity src = s.find(dup_sources_[i]), cp = s.find(dup_copies_[i]);
        const auto* ts = src.is_null() ? nullptr : s.world().get<Transform>(src);
        const auto* tc = cp.is_null() ? nullptr : s.world().get<Transform>(cp);
        if (!ts || !tc || s.parent(src) != s.parent(cp)) { repeat = false; break; }
        const math::Vec3 d = tc->position - ts->position;
        if (i == 0) step = d;
        else if (math::length(d - step) > 1e-4f) repeat = false;
    }
    repeat = repeat && math::length(step) > 1e-5f;
    std::vector<Uuid> created;
    for (const Uuid& u : selection_) {
        const Entity copy = s.duplicate(s.find(u));
        if (copy.is_null()) continue;
        created.push_back(s.uuid(copy));
        if (Transform* t = repeat ? s.world().get<Transform>(copy) : nullptr) t->position = t->position + step;
        // Numbered, unique among its siblings (ADR-1260): Crate_01 -> Crate_02, Lamp -> Lamp (1).
        if (Name* nm = s.world().get<Name>(copy)) {
            const Entity parent = s.parent(copy);
            const std::vector<Entity> sibs = parent.is_null() ? s.roots() : s.children(parent);
            nm->value = next_copy_name(nm->value, [&](std::string_view cand) {
                return std::ranges::any_of(sibs, [&](Entity o) {
                    const Name* on = s.world().get<Name>(o);
                    return o != copy && on && on->value == cand;
                });
            });
        }
    }
    s.update_transforms();
    dup_sources_ = selection_;
    dup_copies_ = created;
    if (play_state_ == PlayState::Editing) {
        auto after = capture_subtrees(s, created);
        // The sibling after which the copies were inserted changes ordering: capture it too.
        undo_.push({"Duplicate", absent(after), after});
        update_title();
    }
    selection_ = created;
}

Entity Editor::group_selected() {
    prune_selection();
    if (selection_.empty()) return kNullEntity;
    Scene& s = active_scene();
    const auto selected = [this, &s](Entity e) { return std::ranges::find(selection_, s.uuid(e)) != selection_.end(); };
    std::vector<Entity> roots;
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        if (e.is_null()) continue;
        bool nested = false;
        for (Entity p = s.parent(e); !p.is_null() && !nested; p = s.parent(p)) nested = selected(p);
        if (!nested) roots.push_back(e);
    }
    if (roots.empty()) return kNullEntity;
    Entity parent = s.parent(roots.front());
    for (const Entity r : roots)
        if (s.parent(r) != parent) parent = kNullEntity;
    std::vector<Uuid> ids;
    math::Vec3 centre{};
    for (const Entity r : roots) {
        ids.push_back(s.uuid(r));
        centre = centre + s.world_matrix(r).transform_point({});
    }
    centre = centre * (1.0f / static_cast<float>(roots.size()));
    auto before = capture(s, ids);
    const Entity g = s.create("Group", parent);
    const math::Mat4 parent_world = parent.is_null() ? math::Mat4{} : s.world_matrix(parent);
    if (Transform* t = s.world().get<Transform>(g)) t->position = math::inverse(parent_world).transform_point(centre);
    if (s.parent(roots.front()) == parent) (void)s.move_before(g, roots.front());
    s.update_transforms();
    for (const Entity r : roots) {
        const math::Mat4 world = s.world_matrix(r);
        if (!s.move_before(r, kNullEntity, g)) continue;
        if (Transform* t = s.world().get<Transform>(r))
            math::decompose(math::inverse(s.world_matrix(g)) * world, t->position, t->rotation, t->scale);
    }
    s.update_transforms();
    const Uuid gid = s.uuid(g);
    if (play_state_ == PlayState::Editing) {
        before.insert(before.begin(), EntityState{gid, std::nullopt});
        std::vector<Uuid> after_ids{gid};
        after_ids.insert(after_ids.end(), ids.begin(), ids.end());
        undo_.push({"Group", std::move(before), capture(s, after_ids)});
        update_title();
    }
    selection_ = {gid};
    return g;
}

bool Editor::reparent(Entity e, Entity new_parent, Entity before) {
    Scene& s = active_scene();
    if (e.is_null()) return false;
    const Uuid id = s.uuid(e);
    auto snap = capture(s, {id});
    const math::Mat4 world = s.world_matrix(e);
    bool ok = before.is_null() ? s.move_before(e, kNullEntity, new_parent) : s.move_before(e, before);
    if (!ok) return false;
    // Keep the world-space placement.
    const Entity p = s.parent(e);
    const math::Mat4 parent_world = p.is_null() ? math::Mat4{} : s.world_matrix(p);
    if (Transform* t = s.world().get<Transform>(e)) math::decompose(math::inverse(parent_world) * world, t->position, t->rotation, t->scale);
    s.update_transforms();
    if (play_state_ == PlayState::Editing) record_edit("Reparent", std::move(snap));
    return true;
}

void Editor::rename(Entity e, std::string name) {
    Scene& s = active_scene();
    Name* n = s.world().get<Name>(e);
    if (!n || n->value == name) return;
    std::vector<Uuid> ids{s.uuid(e)};
    if (const Entity root = instance_root(s, e); !root.is_null() && root != e) ids.push_back(s.uuid(root));
    auto before = capture(s, ids);
    n->value = std::move(name);
    mark_prefab_overrides(e, before);
    record_edit("Rename", std::move(before));
}

void Editor::begin_inline_rename(Entity e) {
    Scene& s = active_scene();
    const Name* n = s.world().alive(e) ? s.world().get<Name>(e) : nullptr;
    if (!n) return;
    inline_rename_id_ = s.uuid(e);
    inline_rename_buf_ = n->value;
    inline_rename_frames_ = 0;
}

void Editor::commit_inline_rename() {
    const Uuid id = std::exchange(inline_rename_id_, Uuid{});
    if (id.is_nil()) return;
    std::string name = inline_rename_buf_;
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
    while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.erase(name.begin());
    if (name.empty()) return; // an empty name is not a rename
    if (const Entity e = active_scene().find(id); !e.is_null()) rename(e, std::move(name));
}

Entity Editor::instantiate_asset(const Uuid& asset) {
    if (!db_ || !cache_) return kNullEntity;
    auto model = cache_->model_now(asset); // the hierarchy is needed now, even mid-import (ADR-2611)
    if (!model) {
        notify("cannot load model: " + model.error().message, true);
        return kNullEntity;
    }
    const assets::AssetRecord* rec = db_->find(asset);
    const std::string name = rec ? fs::Path(rec->path).stem().string() : std::string("Model");
    Scene& s = active_scene();
    const Entity root = runtime::instantiate_model(s, asset, (*model)->cpu, name);
    s.world().get<Transform>(root)->position = camera_.target;
    s.update_transforms();
    if (play_state_ == PlayState::Editing) {
        auto after = capture_subtrees(s, {s.uuid(root)});
        undo_.push({"Add " + name, absent(after), after});
        update_title();
    }
    selection_ = {s.uuid(root)};
    return root;
}

// ---- prefabs -------------------------------------------------------------------------------------

procgen::ProceduralGraphSettings Editor::procedural_graph_settings() const {
    procgen::ProceduralGraphSettings ps;
    if (db_) {
        ps.loader = procgen::procedural_graph_directory_loader(db_->assets_dir());
        ps.resolve = [this](std::string_view path) {
            const assets::AssetRecord* rec = db_ ? db_->find_path(path) : nullptr;
            return rec ? rec->uuid : Uuid{};
        };
    }
    ps.prefabs = prefab_loader();
    ps.surface_revision = [](scene::Scene& s) { return terrain::surface_revision(s); };
    ps.surface = [](scene::Scene& s) -> graph::SurfaceSampler {
        if (s.world().count<terrain::TerrainComponent>() == 0) return {}; // no terrain: points keep their height
        return [&s](float x, float z, graph::SurfaceHit& hit) {
            const auto sample = terrain::sample_at(s, x, z);
            if (!sample) return false;
            hit.height = sample->height;
            hit.normal = sample->normal;
            hit.layers = sample->layer_weights; // Set Attribute layer source (ADR-2705)
            hit.has_layers = true;
            return true;
        };
    };
    // Mesh Surface nodes scatter over a static MeshRenderer's CPU geometry, as in the player
    // (ADR-2519); without it Studio reported "no meshes" for graphs that work in a build (ADR-2682).
    // Sculpting under large graphs stays interactive: rebuilds take at most about 8 ms a frame,
    // and projecting components wait until the terrain has held still for 8 frames (ADR-2687).
    ps.rebuild_budget_seconds = 0.008;
    ps.surface_settle_updates = 8;
    ps.mesh_data = [this](scene::Scene& target, scene::Entity e, graph::ProceduralMesh& local) {
        auto mesh = runtime::static_mesh_data(target, e, db_.get());
        if (!mesh) return false;
        local.positions.reserve(mesh->vertices.size());
        for (const render::Vertex3D& v : mesh->vertices)
            local.positions.push_back(v.position);
        local.indices = std::move(mesh->indices);
        return true;
    };
    return ps;
}

PrefabLoader Editor::prefab_loader() const {
    return [this](const Uuid& asset) -> Result<Prefab> {
        if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
        const assets::AssetRecord* rec = db_->find(asset);
        if (!rec || rec->kind != assets::AssetKind::Prefab)
            return make_error(ErrorCode::NotFound, "prefab asset " + asset.to_string() + " not found");
        return load_prefab_file(db_->source_path(*rec));
    };
}

Result<Prefab> Editor::load_prefab(const Uuid& asset) const {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    return load_resolved_prefab(asset, prefab_loader());
}

Result<std::vector<scene::PrefabLevel>> Editor::prefab_levels(Entity e) {
    return scene::prefab_levels(active_scene(), e, prefab_loader());
}

Status Editor::write_prefab_asset(const Uuid& asset, const Prefab& prefab) {
    const assets::AssetRecord* rec = db_ ? db_->find(asset) : nullptr;
    if (!rec) return make_error(ErrorCode::NotFound, "prefab asset " + asset.to_string() + " not found");
    const std::string text = json::stringify(prefab_to_json(prefab)) + "\n";
    // Transactional, like save_prefab_file: the replaced save becomes a Previous Version (ADR-0461).
    GAMUT_TRY_STATUS(fs::write_safely(db_->source_path(*rec), text, {.validate = json::document_validator("gamut.prefab")}));
    written_prefabs_[rec->path] = fnv1a64(text);
    if (thumbnails_) thumbnails_->invalidate(asset);
    prefab_levels_cache_.time = -1.0;
    return {};
}

Result<Uuid> Editor::create_prefab(Entity e, std::string_view relative_path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop playing to create prefabs");
    Scene& s = *scene_;
    if (!s.world().alive(e)) return make_error(ErrorCode::InvalidArgument, "no entity");
    std::string rel(relative_path);
    if (rel.empty()) {
        std::string base = s.world().get<Name>(e) ? s.world().get<Name>(e)->value : std::string("Prefab");
        for (char& ch : base)
            if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '-' && ch != '_') ch = '_';
        if (base.empty()) base = "Prefab";
        rel = "prefabs/" + base + std::string(kPrefabExtension);
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = std::format("prefabs/{}_{}{}", base, i, kPrefabExtension);
    } else if (!rel.ends_with(kPrefabExtension)) {
        rel += kPrefabExtension;
    }
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    const Prefab prefab = make_prefab(s, e);
    const std::string text = json::stringify(prefab_to_json(prefab)) + "\n";
    std::error_code ec;
    sfs::create_directories((db_->assets_dir() / *clean).parent_path(), ec);
    GAMUT_TRY_STATUS(fs::write_text_atomic(db_->assets_dir() / *clean, text));
    written_prefabs_[*clean] = fnv1a64(text);
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(*clean);
    if (!rec) return make_error(ErrorCode::IoError, "prefab was written but not registered: " + *clean);
    const Uuid asset = rec->uuid;
    auto before = capture_subtrees(s, {s.uuid(e)});
    link_as_instance(s, e, asset);
    record_edit("Create prefab", std::move(before));
    notify("Created prefab " + *clean);
    return asset;
}

Entity Editor::instantiate_prefab(const Uuid& asset, Entity parent) {
    auto prefab = load_prefab(asset);
    if (!prefab) {
        notify("cannot load prefab: " + prefab.error().message, true);
        return kNullEntity;
    }
    Scene& s = active_scene();
    InstantiateOptions o;
    o.parent = parent;
    if (parent.is_null()) o.position = camera_.target;
    auto root = scene::instantiate(s, *prefab, asset, o);
    if (!root) {
        notify("cannot instantiate prefab: " + root.error().message, true);
        return kNullEntity;
    }
    s.update_transforms();
    if (play_state_ == PlayState::Editing) {
        auto after = capture_subtrees(s, {s.uuid(*root)});
        undo_.push({"Add " + prefab->name, absent(after), after});
        update_title();
    }
    selection_ = {s.uuid(*root)};
    return *root;
}

namespace {
// Pads `before`/`after` so undo removes created entities and restores deleted ones.
void pair_states(std::vector<EntityState>& before, std::vector<EntityState>& after) {
    for (const auto& st : before)
        if (std::none_of(after.begin(), after.end(), [&](const EntityState& x) { return x.uuid == st.uuid; }))
            after.push_back({st.uuid, std::nullopt});
    for (const auto& st : after)
        if (std::none_of(before.begin(), before.end(), [&](const EntityState& x) { return x.uuid == st.uuid; }))
            before.push_back({st.uuid, std::nullopt});
}
} // namespace

// Replace Selected (ADR-1244): every top-level selected object becomes an instance of a model or
// prefab asset in the same place (parent, Hierarchy position and local transform), as Unreal's
// Replace Selected Actors with. One undo step; parts inside another prefab instance are skipped.
std::size_t Editor::replace_selected(const Uuid& asset) {
    if (!db_ || play_state_ != PlayState::Editing) return 0;
    const assets::AssetRecord* rec = db_->find(asset);
    if (!rec || (rec->kind != assets::AssetKind::Model && rec->kind != assets::AssetKind::Prefab)) {
        notify("Replace Selected needs a model or prefab asset", true);
        return 0;
    }
    prune_selection();
    Scene& s = *scene_;
    std::vector<Uuid> roots;
    std::size_t skipped = 0;
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        bool covered = false;
        for (const Uuid& v : selection_)
            if (v != u && s.is_descendant(e, s.find(v))) covered = true;
        if (covered) continue;
        const Entity owner = scene::instance_root(s, e);
        if (!owner.is_null() && owner != e && s.world().has<PrefabPart>(e)) {
            ++skipped;
            continue;
        }
        roots.push_back(u);
    }
    if (roots.empty()) {
        if (skipped) notify("Prefab parts cannot be replaced; replace their instance instead", true);
        return 0;
    }
    std::optional<Prefab> prefab;
    const assets::CookedModel* model = nullptr;
    if (rec->kind == assets::AssetKind::Prefab) {
        auto p = load_prefab(asset);
        if (!p) {
            notify("cannot load prefab: " + p.error().message, true);
            return 0;
        }
        prefab = std::move(*p);
    } else {
        if (!cache_) return 0;
        auto m = cache_->model_now(asset);
        if (!m) {
            notify("cannot load model: " + m.error().message, true);
            return 0;
        }
        model = &(*m)->cpu;
    }
    const std::string name = fs::Path(rec->path).stem().string();
    auto before = capture_subtrees(s, roots);
    std::vector<Uuid> created;
    for (const Uuid& u : roots) {
        const Entity old = s.find(u);
        if (old.is_null()) continue;
        const Transform local = s.world().get<Transform>(old) ? *s.world().get<Transform>(old) : Transform{};
        Entity fresh = kNullEntity;
        if (prefab) {
            auto r = scene::instantiate(s, *prefab, asset, InstantiateOptions{.parent = s.parent(old)});
            if (!r) {
                notify("cannot instantiate prefab: " + r.error().message, true);
                continue;
            }
            fresh = *r;
        } else {
            fresh = runtime::instantiate_model(s, asset, *model, name, s.parent(old));
        }
        if (fresh.is_null()) continue;
        (void)s.move_before(fresh, old);
        if (Transform* t = s.world().get<Transform>(fresh)) {
            t->position = local.position;
            t->rotation = local.rotation;
            t->scale = local.scale;
        }
        s.destroy(old);
        created.push_back(s.uuid(fresh));
    }
    s.update_transforms();
    if (created.empty()) return 0;
    auto after = capture_subtrees(s, created);
    auto gone = absent(before);
    after.insert(after.end(), gone.begin(), gone.end());
    auto added = absent(capture_subtrees(s, created));
    before.insert(before.end(), added.begin(), added.end());
    undo_.push({created.size() == 1 ? "Replace with " + name : "Replace " + std::to_string(created.size()) + " with " + name,
                std::move(before), std::move(after)});
    update_title();
    selection_ = created;
    if (skipped) notify(std::to_string(skipped) + " prefab parts were left as they are");
    return created.size();
}

Result<std::size_t> Editor::update_prefab_instances(const Uuid& asset) {
    auto prefab = load_prefab(asset);
    if (!prefab) return std::move(prefab).error();
    Scene& s = *scene_;
    const PrefabLoader loader = prefab_loader();
    // Instances of `asset` and of every prefab that nests it or is (indirectly) a variant of it.
    std::vector<std::pair<Uuid, Prefab>> resolved{{asset, std::move(*prefab)}};
    std::vector<Uuid> unaffected;
    std::vector<std::pair<Uuid, std::size_t>> roots; // instance root uuid, index into resolved
    for (const Entity e : find_instances(s)) {
        const Uuid a = s.world().get<PrefabInstance>(e)->prefab;
        if (std::find(unaffected.begin(), unaffected.end(), a) != unaffected.end()) continue;
        auto it = std::find_if(resolved.begin(), resolved.end(), [&](const auto& r) { return r.first == a; });
        if (it == resolved.end()) {
            auto dep = prefab_depends_on(a, asset, loader);
            if (!dep || !*dep) { // unrelated (or unreadable: left as it is)
                unaffected.push_back(a);
                continue;
            }
            auto p = load_prefab(a);
            if (!p) return std::move(p).error();
            resolved.emplace_back(a, std::move(*p));
            it = resolved.end() - 1;
        }
        roots.emplace_back(s.uuid(e), static_cast<std::size_t>(it - resolved.begin()));
    }
    if (roots.empty()) return std::size_t{0};
    std::vector<Uuid> ids;
    for (const auto& r : roots) ids.push_back(r.first);
    auto before = capture_subtrees(s, ids);
    std::size_t n = 0;
    for (const auto& [id, index] : roots) {
        const Entity root = s.find(id);
        if (root.is_null() || !s.world().has<PrefabInstance>(root)) continue; // removed by an outer update
        GAMUT_TRY_STATUS(update_instance(s, root, resolved[index].second));
        ++n;
    }
    // Undo restores the previous instance content (entities the update removed come back too).
    auto after = capture_subtrees(s, ids);
    pair_states(before, after);
    undo_.push({"Update prefab instances", std::move(before), std::move(after)});
    s.update_transforms();
    prune_selection();
    prefab_levels_cache_.time = -1.0;
    update_title();
    return n;
}

Status Editor::apply_prefab(Entity instance) {
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop playing to apply prefab changes");
    Scene& s = *scene_;
    const Entity root = instance_root(s, instance);
    if (root.is_null()) return make_error(ErrorCode::InvalidArgument, "not a prefab instance");
    const Uuid asset = s.world().get<PrefabInstance>(root)->prefab;
    auto previous = load_prefab(asset);
    if (!previous) return std::move(previous).error();
    auto before = capture_subtrees(s, {s.uuid(root)});
    auto applied = apply_instance(s, root, *previous, asset, prefab_loader());
    if (!applied) return std::move(applied).error(); // e.g. it would make the prefab contain itself
    GAMUT_TRY_STATUS(write_prefab_asset(asset, *applied));
    record_edit("Apply prefab", std::move(before));
    auto n = update_prefab_instances(asset);
    if (!n) return std::move(n).error();
    const assets::AssetRecord* rec = db_->find(asset);
    notify(std::format("Applied to {} ({} instance{} in this scene)", rec ? rec->path : asset.to_string(), *n,
                       *n == 1 ? "" : "s"));
    return {};
}

Result<Uuid> Editor::create_prefab_variant(const Uuid& base, std::string_view relative_path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const assets::AssetRecord* base_rec = db_->find(base);
    if (!base_rec || base_rec->kind != assets::AssetKind::Prefab)
        return make_error(ErrorCode::NotFound, "prefab asset " + base.to_string() + " not found");
    auto resolved = load_prefab(base);
    if (!resolved) return std::move(resolved).error();
    std::string rel(relative_path);
    if (rel.empty()) {
        const sfs::path bp(base_rec->path);
        const std::string folder = bp.parent_path().generic_string();
        const std::string stem = bp.stem().string() + "_Variant";
        const auto make = [&](const std::string& name) { return (folder.empty() ? name : folder + "/" + name) + std::string(kPrefabExtension); };
        rel = make(stem);
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = make(std::format("{}_{}", stem, i));
    } else if (!rel.ends_with(kPrefabExtension)) {
        rel += kPrefabExtension;
    }
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    if (sfs::exists(db_->assets_dir() / *clean)) return make_error(ErrorCode::InvalidArgument, *clean + " already exists");
    auto variant = make_variant(*resolved, base);
    if (!variant) return std::move(variant).error();
    const std::string text = json::stringify(prefab_to_json(*variant)) + "\n";
    std::error_code ec;
    sfs::create_directories((db_->assets_dir() / *clean).parent_path(), ec);
    GAMUT_TRY_STATUS(fs::write_text_atomic(db_->assets_dir() / *clean, text));
    written_prefabs_[*clean] = fnv1a64(text);
    (void)db_->refresh();
    const assets::AssetRecord* rec = db_->find_path(*clean);
    if (!rec) return make_error(ErrorCode::IoError, "prefab was written but not registered: " + *clean);
    notify("Created variant " + *clean + " of " + base_rec->path);
    return rec->uuid;
}

Status Editor::apply_prefab_override(Entity e, std::string_view component, std::size_t level, std::string_view field) {
    if (play_state_ != PlayState::Editing) return make_error(ErrorCode::InvalidArgument, "stop playing to apply prefab changes");
    Scene& s = *scene_;
    const Entity root = instance_root(s, e);
    if (root.is_null()) return make_error(ErrorCode::InvalidArgument, "not a prefab instance");
    const Uuid scene_asset = s.world().get<PrefabInstance>(root)->prefab;
    auto before = capture_subtrees(s, {s.uuid(root)});
    auto edits = apply_override(s, e, component, level, prefab_loader(), field);
    if (!edits) return std::move(edits).error();
    for (const auto& edit : *edits) GAMUT_TRY_STATUS(write_prefab_asset(edit.asset, edit.prefab));
    record_edit(field.empty() ? "Apply override" : "Apply field", std::move(before));
    // Every edited prefab is the scene instance's prefab or one it depends on.
    std::vector<Uuid> updated;
    for (const auto& edit : *edits)
        if (std::find(updated.begin(), updated.end(), edit.asset) == updated.end()) {
            auto n = update_prefab_instances(edit.asset);
            if (!n) return std::move(n).error();
            updated.push_back(edit.asset);
        }
    if (edits->empty()) {
        auto n = update_prefab_instances(scene_asset);
        if (!n) return std::move(n).error();
    }
    return {};
}

Status Editor::revert_prefab_override(Entity e, std::string_view component, std::string_view field) {
    Scene& s = active_scene();
    const Entity root = instance_root(s, e);
    if (root.is_null()) return make_error(ErrorCode::InvalidArgument, "not a prefab instance");
    auto prefab = load_prefab(s.world().get<PrefabInstance>(root)->prefab);
    if (!prefab) return std::move(prefab).error();
    auto before = capture_subtrees(s, {s.uuid(root)});
    if (!remove_override(s, e, component, *prefab, field)) return {};
    GAMUT_TRY_STATUS(update_instance(s, root, *prefab));
    if (play_state_ == PlayState::Editing) {
        auto after = capture_subtrees(s, {s.uuid(root)});
        pair_states(before, after);
        undo_.push({field.empty() ? "Revert override" : "Revert field", std::move(before), std::move(after)});
        update_title();
    }
    s.update_transforms();
    prune_selection();
    prefab_levels_cache_.time = -1.0;
    return {};
}

Status Editor::restore_prefab_part(Entity root, const Uuid& part) {
    Scene& s = active_scene();
    if (root.is_null() || !s.world().has<PrefabInstance>(root)) return make_error(ErrorCode::InvalidArgument, "not a prefab instance");
    auto prefab = load_prefab(s.world().get<PrefabInstance>(root)->prefab);
    if (!prefab) return std::move(prefab).error();
    auto before = capture_subtrees(s, {s.uuid(root)});
    if (!restore_removed(s, root, part)) return {};
    GAMUT_TRY_STATUS(update_instance(s, root, *prefab));
    if (play_state_ == PlayState::Editing) {
        auto after = capture_subtrees(s, {s.uuid(root)});
        pair_states(before, after);
        undo_.push({"Restore prefab entity", std::move(before), std::move(after)});
        update_title();
    }
    s.update_transforms();
    prune_selection();
    prefab_levels_cache_.time = -1.0;
    return {};
}

Status Editor::revert_prefab(Entity instance) {
    Scene& s = active_scene();
    const Entity root = instance_root(s, instance);
    if (root.is_null()) return make_error(ErrorCode::InvalidArgument, "not a prefab instance");
    auto prefab = load_prefab(s.world().get<PrefabInstance>(root)->prefab);
    if (!prefab) return std::move(prefab).error();
    auto before = capture_subtrees(s, {s.uuid(root)});
    GAMUT_TRY_STATUS(update_instance(s, root, *prefab, /*keep_overrides=*/false));
    if (play_state_ == PlayState::Editing) {
        auto after = capture_subtrees(s, {s.uuid(root)});
        pair_states(before, after);
        undo_.push({"Revert prefab", std::move(before), std::move(after)});
        update_title();
    }
    s.update_transforms();
    prune_selection();
    return {};
}

void Editor::unpack_prefab(Entity instance) {
    Scene& s = active_scene();
    const Entity root = instance_root(s, instance);
    if (root.is_null()) return;
    auto before = capture_subtrees(s, {s.uuid(root)});
    const PrefabLoader loader = prefab_loader();
    if (auto prefab = load_prefab(s.world().get<PrefabInstance>(root)->prefab)) {
        // One level: nested instances (and a variant's base) become instances of their own.
        unpack_instance(s, root, *prefab, &loader);
    } else {
        // Missing prefab: drop the links of this instance, keep nested scene instances.
        std::vector<Entity> stack{root};
        while (!stack.empty()) {
            const Entity e = stack.back();
            stack.pop_back();
            if (e != root && s.world().has<PrefabInstance>(e)) continue; // nested instances stay instances
            s.world().remove<PrefabInstance>(e);
            s.world().remove<PrefabPart>(e);
            for (const Entity c : s.children(e)) stack.push_back(c);
        }
    }
    auto after = capture_subtrees(s, {s.uuid(root)});
    pair_states(before, after);
    if (play_state_ == PlayState::Editing) {
        undo_.push({"Unpack prefab", std::move(before), std::move(after)});
        update_title();
    }
    prefab_levels_cache_.time = -1.0;
}

void Editor::mark_prefab_overrides(Entity e, const std::vector<EntityState>& before) {
    Scene& s = active_scene();
    const Entity root = instance_root(s, e);
    if (root.is_null()) return;
    const Uuid id = s.uuid(e);
    const json::Value* old = nullptr;
    for (const auto& st : before)
        if (st.uuid == id && st.snapshot) old = &*st.snapshot;
    if (!old) return;
    const json::Value now = s.save_entity(e);
    const auto changed = scene::override_changes(*old, now);
    if (changed.empty()) return;
    auto prefab = load_prefab(s.world().get<PrefabInstance>(root)->prefab);
    if (!prefab) return; // missing prefab: the instance keeps its content anyway
    for (const auto& [k, f] : changed) (void)mark_override(s, e, k, *prefab, f);
}

void Editor::undo() {
    if (play_state_ != PlayState::Editing) return;
    const SceneCommand* c = undo_.next_undo();
    if (!c) return;
    const std::string label = c->label;
    if (auto st = undo_.undo(*scene_); !st.ok()) notify("undo failed: " + st.error().message, true);
    else notify("Undo " + label);
    prune_selection();
    update_title();
}

void Editor::redo() {
    if (play_state_ != PlayState::Editing) return;
    const SceneCommand* c = undo_.next_redo();
    if (!c) return;
    const std::string label = c->label;
    if (auto st = undo_.redo(*scene_); !st.ok()) notify("redo failed: " + st.error().message, true);
    else notify("Redo " + label);
    prune_selection();
    update_title();
}

// ---- selection -------------------------------------------------------------------------------------

void Editor::select(Entity e, bool additive) {
    Scene& s = active_scene();
    if (e.is_null()) {
        if (!additive) selection_.clear();
        return;
    }
    const Uuid id = s.uuid(e);
    if (additive) {
        const auto it = std::find(selection_.begin(), selection_.end(), id);
        if (it != selection_.end()) selection_.erase(it);
        else selection_.push_back(id);
    } else {
        selection_ = {id};
    }
}

Entity Editor::selected() noexcept {
    if (selection_.empty()) return kNullEntity;
    return active_scene().find(selection_.back());
}

bool Editor::is_selected(Entity e) const {
    const Scene& s = const_cast<Editor*>(this)->active_scene();
    return std::find(selection_.begin(), selection_.end(), s.uuid(e)) != selection_.end();
}

math::Aabb Editor::entity_bounds(Entity e, bool* has_mesh) {
    Scene& s = active_scene();
    math::Aabb local{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}};
    bool mesh = false;
    if (const auto* mr = s.world().get<MeshRendererComponent>(e); mr && cache_) {
        if (!mr->mesh_asset.is_nil()) {
            if (auto m = cache_->model(mr->mesh_asset); m && mr->mesh_index < (*m)->meshes.size()) {
                local = (*m)->meshes[mr->mesh_index].bounds;
                mesh = true;
            }
        } else if (const auto* g = cache_->primitive(mr->primitive)) {
            local = g->bounds;
            mesh = true;
        }
    } else if (const auto* sp = s.world().get<SpriteComponent>(e)) {
        local = {{-sp->pivot.x * sp->size.x, -sp->pivot.y * sp->size.y, -0.01f},
                 {(1 - sp->pivot.x) * sp->size.x, (1 - sp->pivot.y) * sp->size.y, 0.01f}};
        mesh = true;
    } else if (const auto* tm = s.world().get<tilemap::TilemapComponent>(e)) {
        const tilemap::TileBounds b = tilemap::bounds(*tm);
        if (!b.empty()) {
            local = {{static_cast<float>(b.min_x) * tm->cell_size.x, static_cast<float>(b.min_y) * tm->cell_size.y, -0.01f},
                     {static_cast<float>(b.max_x + 1) * tm->cell_size.x, static_cast<float>(b.max_y + 1) * tm->cell_size.y, 0.01f}};
        } else {
            local = {{0, 0, -0.01f}, {tm->cell_size.x, tm->cell_size.y, 0.01f}};
        }
        mesh = true;
    } else if (const auto* dc = s.world().get<gameplay::DecalComponent>(e)) {
        // The projection box (outlined when selected); not pickable, it would cover the surfaces it decorates.
        local = {dc->size * -0.5f, dc->size * 0.5f};
    } else if (const auto* tr = s.world().get<gameplay::TextRenderComponent>(e); tr && tr->visible && !tr->text.empty()) {
        // Estimated from the longest line (about 0.55 em per character), for picking and framing.
        std::size_t lines = 1, longest = 0, run = 0;
        for (std::size_t i = 0; i < tr->text.size(); ++i) {
            const bool brk = tr->text[i] == '\n' || (tr->text[i] == '\\' && i + 1 < tr->text.size() && tr->text[i + 1] == 'n');
            if (brk) {
                ++lines;
                longest = std::max(longest, run);
                run = 0;
                if (tr->text[i] == '\\') ++i;
            } else if ((static_cast<unsigned char>(tr->text[i]) & 0xC0) != 0x80) {
                ++run; // count code points, not UTF-8 bytes
            }
        }
        longest = std::max(longest, run);
        const float size = std::isfinite(tr->size) ? std::max(tr->size, 0.001f) : 0.5f;
        float width = static_cast<float>(longest) * 0.55f * size;
        if (tr->max_width > 0 && width > tr->max_width) {
            lines += static_cast<std::size_t>(width / tr->max_width);
            width = tr->max_width;
        }
        const float height = static_cast<float>(lines) * size;
        const float px = std::clamp(tr->pivot.x, 0.0f, 1.0f), py = std::clamp(tr->pivot.y, 0.0f, 1.0f);
        local = {{-px * width, -py * height, -0.01f}, {(1 - px) * width, (1 - py) * height, 0.01f}};
        mesh = true;
    } else if (const auto* lr = s.world().get<gameplay::LineRendererComponent>(e); lr && lr->enabled && lr->points.size() >= 2 &&
                                                                                    !lr->world_space) {
        math::Aabb box{lr->points.front(), lr->points.front()};
        for (const math::Vec3& p : lr->points) {
            box.min = math::min(box.min, p);
            box.max = math::max(box.max, p);
        }
        const float h = std::max({lr->width_start, lr->width_end, 0.01f}) * 0.5f;
        local = {box.min - math::Vec3{h, h, h}, box.max + math::Vec3{h, h, h}};
        mesh = true;
    } else if (const auto* spline = s.world().get<gameplay::SplineComponent>(e); spline && !spline->points.empty()) {
        // The control points' box (the curve stays close to it), for picking and framing.
        math::Aabb box{{0, 0, 0}, {0, 0, 0}};
        bool any = false;
        for (const math::Vec3& p : spline->points) {
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) continue;
            box = any ? math::Aabb{math::min(box.min, p), math::max(box.max, p)} : math::Aabb{p, p};
            any = true;
        }
        local = {box.min - math::Vec3{0.25f, 0.25f, 0.25f}, box.max + math::Vec3{0.25f, 0.25f, 0.25f}};
    } else if (const auto* fv = s.world().get<gameplay::FogVolumeComponent>(e)) {
        local = {fv->size * -0.5f, fv->size * 0.5f}; // the fog box (outlined when selected)
    } else if (const auto* vol = s.world().get<procgen::ProceduralVolumeComponent>(e)) {
        local = {vol->size * -0.5f, vol->size * 0.5f}; // the volume's box (outlined when selected, ADR-2688)
    } else if (const auto* pv = s.world().get<gameplay::PostProcessVolumeComponent>(e); pv && !pv->global) {
        // The volume's box, or the sphere's bounding cube (outlined when selected, ADR-0418, ADR-1053).
        const math::Vec3 half = pv->shape == gameplay::PostVolumeShape::Sphere ? math::Vec3{pv->radius, pv->radius, pv->radius} : pv->size * 0.5f;
        local = {half * -1.0f, half};
    } else {
        local = {{-0.25f, -0.25f, -0.25f}, {0.25f, 0.25f, 0.25f}};
    }
    if (has_mesh) *has_mesh = mesh;
    return local;
}

void Editor::frame_selected() {
    prune_selection();
    if (selection_.empty()) return;
    Scene& s = active_scene();
    // Frames the world bounds of every selected entity and everything under it, so a character
    // whose mesh lives on a child model is framed whole rather than as a 1 m box at its feet.
    math::Vec3 lo{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    math::Vec3 hi{-lo.x, -lo.y, -lo.z};
    bool any = false;
    const auto add = [&](Entity x, bool fallback) {
        bool has_mesh = false;
        const math::Aabb local = entity_bounds(x, &has_mesh);
        if (!has_mesh && !fallback) return;
        const math::Mat4 m = s.world_matrix(x);
        for (int i = 0; i < 8; ++i) {
            const math::Vec3 corner{(i & 1) ? local.max.x : local.min.x, (i & 2) ? local.max.y : local.min.y,
                                    (i & 4) ? local.max.z : local.min.z};
            const math::Vec3 w = m.transform_point(corner);
            lo = {std::min(lo.x, w.x), std::min(lo.y, w.y), std::min(lo.z, w.z)};
            hi = {std::max(hi.x, w.x), std::max(hi.y, w.y), std::max(hi.z, w.z)};
        }
        any = true;
    };
    std::vector<Entity> stack;
    for (const Uuid& u : selection_) {
        const Entity root = s.find(u);
        if (root.is_null()) continue;
        stack.assign(1, root);
        while (!stack.empty()) {
            const Entity x = stack.back();
            stack.pop_back();
            add(x, false);
            for (const Entity c : s.children(x)) stack.push_back(c);
        }
    }
    if (!any) // nothing in the selection draws: frame the entities' own (default) boxes
        for (const Uuid& u : selection_)
            if (const Entity x = s.find(u); !x.is_null()) add(x, true);
    if (!any) return;
    const math::Vec3 c = (lo + hi) * 0.5f;
    const float radius = std::max(0.5f, math::length(hi - lo) * 0.5f);
    camera_.target = c;
    camera_.distance = radius * 2.8f;
    camera_.cam2d.position = {c.x, c.y};
}

std::size_t Editor::drop_to_floor() {
    prune_selection();
    Scene& s = active_scene();
    if (selection_.empty() || runtime::scene_view_mode(s) == runtime::ViewMode::TwoD) return 0;
    s.update_transforms();
    // The objects to move: selected entities without a selected ancestor, and everything under them.
    std::vector<Entity> roots;
    std::unordered_set<std::uint64_t> moving;
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        if (e.is_null()) continue;
        bool nested = false;
        for (Entity p = s.parent(e); !p.is_null() && !nested; p = s.parent(p)) nested = is_selected(p);
        if (!nested) roots.push_back(e);
    }
    std::vector<Entity> stack;
    auto subtree = [&](Entity root, auto&& fn) {
        stack.assign(1, root);
        while (!stack.empty()) {
            const Entity e = stack.back();
            stack.pop_back();
            fn(e);
            for (const Entity c : s.children(e)) stack.push_back(c);
        }
    };
    for (const Entity r : roots) subtree(r, [&](Entity e) { moving.insert(e.bits()); });

    // World bounds of the visible parts (the origin for empties).
    auto world_box = [&](Entity root) {
        math::Aabb box{{FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
        bool any = false;
        subtree(root, [&](Entity e) {
            bool mesh = false;
            const math::Aabb local = entity_bounds(e, &mesh);
            if (!mesh) return;
            any = true;
            const math::Mat4 m = s.world_matrix(e);
            for (int i = 0; i < 8; ++i) {
                const math::Vec3 c = m.transform_point({i & 1 ? local.max.x : local.min.x, i & 2 ? local.max.y : local.min.y,
                                                        i & 4 ? local.max.z : local.min.z});
                box.min = math::min(box.min, c);
                box.max = math::max(box.max, c);
            }
        });
        if (!any) box.min = box.max = s.world_matrix(root).transform_point({});
        return box;
    };
    // Highest surface below `from` (a downward segment of `length`): other meshes' bounds and terrain.
    if (terrains_) terrains_->update(s);
    auto floor_below = [&](math::Vec3 from, float length) -> std::optional<float> {
        std::optional<float> best;
        const math::Vec3 to = from - math::Vec3{0, length, 0};
        s.world().each<WorldTransform>([&](Entity e, const WorldTransform& wt) {
            if (moving.contains(e.bits())) return;
            bool mesh = false;
            const math::Aabb box = entity_bounds(e, &mesh);
            if (!mesh) return;
            const math::Mat4 inv = math::inverse(wt.matrix);
            const math::Vec3 o = inv.transform_point(from), d = inv.transform_point(to) - o;
            float t0 = 0.0f, t1 = 1.0f;
            const float ov[3] = {o.x, o.y, o.z}, dv[3] = {d.x, d.y, d.z};
            const float mn[3] = {box.min.x, box.min.y, box.min.z}, mx[3] = {box.max.x, box.max.y, box.max.z};
            for (int a = 0; a < 3; ++a) {
                if (std::abs(dv[a]) < 1e-9f) {
                    if (ov[a] < mn[a] || ov[a] > mx[a]) return;
                    continue;
                }
                float ta = (mn[a] - ov[a]) / dv[a], tb = (mx[a] - ov[a]) / dv[a];
                if (ta > tb) std::swap(ta, tb);
                t0 = std::max(t0, ta);
                t1 = std::min(t1, tb);
                if (t0 > t1) return;
            }
            if (t0 <= 0.0f) return; // starts inside it (a room around the object): look further down
            const float y = from.y - t0 * length;
            if (!best || y > *best) best = y;
        });
        if (const auto hit = terrain::raycast(s, from, {0, -1, 0}, length); hit && (!best || hit->point.y > *best)) best = hit->point.y;
        return best;
    };

    std::vector<Uuid> ids;
    for (const Entity r : roots) ids.push_back(s.uuid(r));
    auto before = capture(s, ids);
    std::size_t moved = 0;
    for (const Entity r : roots) {
        const math::Aabb box = world_box(r);
        const math::Vec3 centre = (box.min + box.max) * 0.5f;
        const auto floor = floor_below(centre, 100000.0f);
        if (!floor) continue;
        const float dy = *floor - box.min.y;
        if (std::abs(dy) < 1e-5f) continue;
        Transform* t = s.world().get<Transform>(r);
        if (!t) continue;
        const Entity p = s.parent(r);
        const math::Mat4 world = math::Mat4::translation({0, dy, 0}) * s.world_matrix(r);
        const math::Mat4 parent_world = p.is_null() ? math::Mat4{} : s.world_matrix(p);
        math::decompose(math::inverse(parent_world) * world, t->position, t->rotation, t->scale);
        s.update_transforms();
        ++moved;
    }
    if (moved == 0) {
        notify("Nothing below the selection to drop onto");
        return 0;
    }
    record_edit(moved == 1 ? "Drop to floor" : "Drop to floor (" + std::to_string(moved) + ")", std::move(before));
    return moved;
}

// Slab test of a ray against an entity's local bounds (ray transformed into local space).
Entity Editor::pick(math::Vec2 pixel, math::Vec2 size) {
    Scene& s = active_scene();
    if (size.x <= 0 || size.y <= 0) return kNullEntity;
    const bool two_d = runtime::scene_view_mode(s) == runtime::ViewMode::TwoD;
    Entity best = kNullEntity;
    if (two_d) {
        const math::Vec2 world = camera_.camera2d(size.y).screen_to_world(pixel, size.x, size.y);
        std::int32_t best_layer = std::numeric_limits<std::int32_t>::min();
        s.world().each<SpriteComponent, WorldTransform>([&](Entity e, const SpriteComponent& sp, const WorldTransform& wt) {
            if (is_editor_unpickable(e)) return;
            const math::Vec3 local = math::inverse(wt.matrix).transform_point({world.x, world.y, 0});
            const float x0 = -sp.pivot.x * sp.size.x, y0 = -sp.pivot.y * sp.size.y;
            if (local.x >= x0 && local.x <= x0 + sp.size.x && local.y >= y0 && local.y <= y0 + sp.size.y &&
                sp.layer >= best_layer) {
                best_layer = sp.layer;
                best = e;
            }
        });
        // Tilemaps are hit on painted cells.
        s.world().each<tilemap::TilemapComponent, WorldTransform>([&](Entity e, const tilemap::TilemapComponent& tm,
                                                                      const WorldTransform& wt) {
            if (tm.layer < best_layer || is_editor_unpickable(e)) return;
            const math::Vec3 local = math::inverse(wt.matrix).transform_point({world.x, world.y, 0});
            const auto cx = static_cast<std::int32_t>(std::floor(local.x / std::max(tm.cell_size.x, 1e-6f)));
            const auto cy = static_cast<std::int32_t>(std::floor(local.y / std::max(tm.cell_size.y, 1e-6f)));
            if (tm.tile(cx, cy) >= 0) {
                best_layer = tm.layer;
                best = e;
            }
        });
        return best;
    }
    // Icons of lights, cameras and sounds win over meshes unless a mesh hides them (ADR-1146, ADR-1502).
    if (const Entity icon = pick_viewport_icon(pixel, size); !icon.is_null()) return icon;
    const render::Camera3D cam = camera_.camera3d();
    const math::Mat4 inv_vp = math::inverse(cam.projection(size.x / size.y) * cam.view);
    const float nx = pixel.x / size.x * 2.0f - 1.0f, ny = 1.0f - pixel.y / size.y * 2.0f;
    const math::Vec4 n4 = inv_vp * math::Vec4{nx, ny, 0.0f, 1.0f};
    const math::Vec4 f4 = inv_vp * math::Vec4{nx, ny, 1.0f, 1.0f};
    const math::Vec3 origin{n4.x / n4.w, n4.y / n4.w, n4.z / n4.w};
    const math::Vec3 far_point{f4.x / f4.w, f4.y / f4.w, f4.z / f4.w};
    float best_t = std::numeric_limits<float>::max();
    s.world().each<WorldTransform>([&](Entity e, const WorldTransform& wt) {
        if (is_editor_unpickable(e)) return;
        bool has_mesh = false;
        const math::Aabb box = entity_bounds(e, &has_mesh);
        if (!has_mesh && !s.world().has<CameraComponent>(e) && !s.world().has<LightComponent>(e)) return;
        const math::Mat4 inv = math::inverse(wt.matrix);
        const math::Vec3 o = inv.transform_point(origin);
        const math::Vec3 d = inv.transform_point(far_point) - o;
        float t0 = 0.0f, t1 = 1.0f;
        const float ov[3] = {o.x, o.y, o.z}, dv[3] = {d.x, d.y, d.z};
        const float mn[3] = {box.min.x, box.min.y, box.min.z}, mx[3] = {box.max.x, box.max.y, box.max.z};
        for (int a = 0; a < 3; ++a) {
            if (std::abs(dv[a]) < 1e-9f) {
                if (ov[a] < mn[a] || ov[a] > mx[a]) return;
                continue;
            }
            float ta = (mn[a] - ov[a]) / dv[a], tb = (mx[a] - ov[a]) / dv[a];
            if (ta > tb) std::swap(ta, tb);
            t0 = std::max(t0, ta);
            t1 = std::min(t1, tb);
            if (t0 > t1) return;
        }
        if (t0 < best_t) {
            best_t = t0;
            best = e;
        }
    });
    // Terrains are hit on their surface (t is a fraction of the near-far segment, like above).
    const float segment = math::length(far_point - origin);
    if (segment > 0.0f) {
        if (terrains_) terrains_->update(s);
        if (const auto hit = terrain::raycast(s, origin, (far_point - origin) * (1.0f / segment), segment);
            hit && hit->distance / segment < best_t && !is_editor_unpickable(hit->entity))
            best = hit->entity;
    }
    return best;
}

// ---- play mode ---------------------------------------------------------------------------------------

void Editor::play() {
    if (play_state_ == PlayState::Paused) {
        if (replay_ && (replay_->done() || replay_->diverged())) return; // a finished replay stays paused
        play_state_ = PlayState::Playing;
        return;
    }
    if (play_state_ == PlayState::Playing) return;
    start_play(0, net_settings_.mode == NetPlaySettings::Mode::Host);
}

Entity Editor::find_play_spawn_player(Scene& s) const {
    const bool two_d = runtime::scene_view_mode(s) == runtime::ViewMode::TwoD;
    const auto is_player_name = [&](Entity e) {
        const auto* n = s.world().get<scene::Name>(e);
        if (!n) return false;
        std::string lower = n->value;
        for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return lower.find("player") != std::string::npos;
    };
    Entity first = kNullEntity, named = kNullEntity;
    const auto consider = [&](Entity e) {
        if (first.is_null()) first = e;
        if (named.is_null() && is_player_name(e)) named = e;
    };
    if (two_d) s.world().each<physics::CharacterController2DComponent>([&](Entity e, const auto&) { consider(e); });
    else s.world().each<physics::CharacterControllerComponent>([&](Entity e, const auto&) { consider(e); });
    if (!named.is_null()) return named;
    if (!first.is_null()) return first;
    Entity by_name = kNullEntity;
    s.world().each<scene::Name>([&](Entity e, const scene::Name& n) {
        if (by_name.is_null() && n.value == "Player") by_name = e;
    });
    return by_name;
}

bool Editor::play_from_here() {
    if (play_state_ != PlayState::Editing || !scene_) return false;
    if (find_play_spawn_player(*scene_).is_null()) {
        notify("Play From Here needs a player: an object with a Character Controller (or one named Player).", true);
        return false;
    }
    math::Vec3 point = camera_.target;
    if (runtime::scene_view_mode(*scene_) == runtime::ViewMode::TwoD) {
        point = {camera_.cam2d.position.x, camera_.cam2d.position.y, 0.0f};
    } else {
        // Stand on the highest surface (mesh or terrain, ADR-1204) under the target within 50 m
        // above or below it; the player's own meshes are not ground.
        const Entity player = find_play_spawn_player(*scene_);
        if (const auto hit = raycast_surfaces(point + math::Vec3{0, 50.0f, 0}, {0, -1, 0}, 100.0f,
                                              [player](Entity e) { return e == player; }))
            point = hit->point;
    }
    play_spawn_ = point;
    play_spawn_applied_ = false;
    start_play(0, net_settings_.mode == NetPlaySettings::Mode::Host);
    play_spawn_.reset();
    return play_state_ != PlayState::Editing && play_spawn_applied_;
}

void Editor::play_host() {
    if (play_state_ != PlayState::Editing) return;
    net_settings_.mode = NetPlaySettings::Mode::Host;
    start_play(0, true);
}

Status Editor::set_net_settings(NetPlaySettings s) {
    if (!s.conditions.empty())
        if (auto c = net::parse_conditions(s.conditions); !c) return make_error(ErrorCode::InvalidArgument, "link conditions: " + c.error().message);
    if (s.insecure && !s.password.empty()) return make_error(ErrorCode::InvalidArgument, "a password needs encryption; turn off insecure");
    if (s.max_clients == 0 || s.max_clients > 64) return make_error(ErrorCode::InvalidArgument, "max clients must be 1-64");
    if (s.port == 0) return make_error(ErrorCode::InvalidArgument, "port must be 1-65535");
    if (s.editor_clients > 3) return make_error(ErrorCode::InvalidArgument, "in-editor clients must be 0-3");
    if (s.editor_clients > s.max_clients) return make_error(ErrorCode::InvalidArgument, "more in-editor clients than max clients");
    net_settings_ = std::move(s);
    return {};
}

std::string Editor::join_command() const {
    std::string cmd = "gamut run \"";
    cmd += project_ ? project_->root().string() : std::string("<project>");
    cmd += std::format("\" --connect 127.0.0.1:{} --name player2", net_settings_.port);
    if (net_settings_.insecure) cmd += " --insecure";
    else if (!server_key_.empty()) cmd += " --server-key " + server_key_;
    if (!net_settings_.password.empty()) cmd += " --password <password>";
    return cmd;
}

Status Editor::start_hosting() {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project");
    net::UdpOptions uo;
    uo.port = net_settings_.port;
    uo.max_peers = net_settings_.max_clients + 4u; // room to tell extra peers the server is full
    auto transport = net::create_udp_transport(uo);
    if (!transport) return std::move(transport).error();
    std::unique_ptr<net::Transport> t = std::move(*transport);
    if (!net_settings_.conditions.empty()) {
        auto c = net::parse_conditions(net_settings_.conditions);
        if (!c) return std::move(c).error();
        t = net::with_conditions(std::move(t), *c);
    }
    server_key_.clear();
    if (!net_settings_.insecure) {
        // Same key file as `gamut serve` / `gamut run --host`, so pinned keys keep working.
        auto kp = net::load_or_create_key(project_->root() / ".gamut" / "server.key");
        if (!kp) return std::move(kp).error();
        net::SecureOptions sec;
        sec.server_secret = kp->secret;
        sec.password = net_settings_.password;
        t = net::with_encryption(std::move(t), std::move(sec));
        server_key_ = net::key_to_hex(kp->public_key);
    }
    net::ServerOptions so;
    so.game_id = net::make_game_id(project_->settings().name, scene_path_);
    so.max_clients = net_settings_.max_clients;
    so.host_player = true;
    so.host_name = net_settings_.player_name;
    project::apply_network_settings(project_->settings(), so);
    play_server_ = std::make_unique<net::NetServer>(std::move(t), so);
    play_server_->install(sim_);
    net_send_history_.clear();
    net_receive_history_.clear();
    net_sample_ = 0;
    return {};
}

void Editor::record() {
    if (play_state_ != PlayState::Editing) return;
    if (net_settings_.mode == NetPlaySettings::Mode::Host) notify("captures record offline sessions; recording without hosting");
    auto c = std::make_unique<gameplay::Capture>();
    c->seed = Random(static_cast<std::uint64_t>(platform::Platform::seconds() * 1e9)).next_u64() | 1;
    if (project_) c->project = project_->settings().name;
    c->scene = scene_path_;
    const auto seed = c->seed;
    start_play(seed);
    if (play_state_ != PlayState::Playing) return;
    recording_ = std::move(c);
    captured_input_ = {};
    sim_.input = &captured_input_;
    notify("Recording - Stop saves the capture");
}

Status Editor::replay(const std::filesystem::path& path) {
    if (play_state_ != PlayState::Editing) stop();
    auto c = gameplay::Capture::load(path);
    if (!c) return std::move(c).error();
    if (c->frames.empty()) return make_error(ErrorCode::InvalidArgument, "capture has no frames");
    if (!c->scene.empty() && c->scene != scene_path_)
        notify(std::format("capture was recorded in {}, replaying in {}", c->scene, scene_path_.empty() ? "an unsaved scene" : scene_path_), true);
    auto cap = std::make_unique<gameplay::Capture>(std::move(*c));
    start_play(cap->seed);
    if (play_state_ != PlayState::Playing) return make_error(ErrorCode::InvalidArgument, "cannot start play mode");
    replay_capture_ = std::move(cap);
    replay_ = std::make_unique<gameplay::CaptureReplay>(*replay_capture_);
    replay_result_.clear();
    replay_diverged_ = false;
    sim_.input = &replay_->input();
    notify(std::format("Replaying {} ({} frames)", path.filename().string(), replay_capture_->frames.size()));
    return {};
}

std::vector<std::filesystem::path> Editor::captures() const {
    std::vector<std::filesystem::path> out;
    if (!project_) return out;
    std::error_code ec;
    const auto dir = project_->root() / ".gamut" / "captures";
    for (const auto& e : std::filesystem::directory_iterator(dir, ec))
        if (e.is_regular_file(ec) && e.path().extension() == ".vcapture") out.push_back(e.path());
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        std::error_code e1, e2;
        const auto ta = std::filesystem::last_write_time(a, e1), tb = std::filesystem::last_write_time(b, e2);
        return ta != tb ? ta > tb : a.filename() > b.filename();
    });
    return out;
}

void Editor::tick_play(float dt) {
    if (!replay_) dt *= effective_play_time_scale(); // replays use the recorded (already scaled) time
    // Fixed-step interpolation (ADR-0432) only for live, offline play on a real-time clock:
    // recordings, replays and network sessions compare or send exact simulated poses.
    sim_.interpolate = play_interpolation_ && !replay_ && !recording_ && !play_server_ && play_clients_.empty();
    sim_.fixed_frames = !replay_ && (play_server_ || !play_clients_.empty()); // shared network tick (ADR-2613)
    if (replay_) {
        if (replay_->done() || replay_->diverged()) return;
        dt = replay_->begin_tick();
        sim_.tick(*play_scene_, dt);
        if (!replay_->end_tick(*play_scene_)) {
            replay_diverged_ = true;
            replay_result_ = "Replay diverged at " + replay_->mismatch();
            play_state_ = PlayState::Paused;
            notify(replay_result_, true);
        } else if (replay_->done()) {
            replay_result_ = std::format("Replay matched: {} frames, {} digests", replay_->frame(), replay_->digests_checked());
            play_state_ = PlayState::Paused;
            notify(replay_result_);
        }
        return;
    }
    if (recording_) {
        // The live input is sampled once per frame and fed back through a ReplayInput, so the
        // recording sees exactly the states its replay will.
        const auto state = input_ ? gameplay::sample_input(*input_) : gameplay::InputState{};
        recording_->add_frame(state, dt);
        captured_input_.set(state);
        sim_.tick(*play_scene_, dt);
        captured_input_.end_frame();
        recording_->after_tick(*play_scene_);
        return;
    }
    sim_.tick(*play_scene_, dt);
    tick_editor_clients(dt);
    if (play_server_) {
        // Bandwidth history for the Network window (4 samples per second, last 30 s).
        if ((net_sample_ += dt) >= 0.25f) {
            net_sample_ = 0;
            const auto d = play_server_->diagnostics();
            net_send_history_.push_back(d.send_kbps);
            net_receive_history_.push_back(d.receive_kbps);
            constexpr std::size_t kSamples = 120;
            if (net_send_history_.size() > kSamples) net_send_history_.erase(net_send_history_.begin());
            if (net_receive_history_.size() > kSamples) net_receive_history_.erase(net_receive_history_.begin());
        }
    }
}

void Editor::start_play(std::uint64_t seed, bool networked) {
    if (prefab_stage_) {
        notify("Go back to the scene to play it (prefab mode shows only the prefab).", true);
        return;
    }
    if (safe_mode_) {
        notify("Play is off in safe mode: it runs the project's scripts and plugins. Use Restart Normally first.", true);
        return;
    }
    gizmo_cancel(); // a half-finished drag never leaks into play mode
    end_sequence_preview(); // play the authored scene, not the previewed pose
    end_animation_preview();
    end_ik_posing();
    stop_effect_preview(); // Play starts every effect from its first frame
    // Commit any in-flight inspector edit to the authored scene first.
    if (pending_dirty_ && !pending_before_.empty()) record_edit("Edit", std::move(pending_before_));
    pending_before_.clear();
    pending_dirty_ = false;
    auto copy = std::make_unique<Scene>();
    if (auto st = copy->load(scene_->save()); !st.ok()) {
        notify("cannot start play mode: " + st.error().message, true);
        return;
    }
    play_scene_ = std::move(copy);
    if (play_spawn_) { // Play From Here: move the play copy's player, never the authored scene
        play_spawn_applied_ = false;
        if (const Entity player = find_play_spawn_player(*play_scene_); !player.is_null()) {
            if (Transform* t = play_scene_->world().get<Transform>(player)) {
                play_scene_->update_transforms();
                const Entity parent = play_scene_->parent(player);
                const math::Mat4 parent_world = parent.is_null() ? math::Mat4{} : play_scene_->world_matrix(parent);
                t->position = math::inverse(parent_world).transform_point(*play_spawn_);
                play_scene_->update_transforms();
                play_spawn_applied_ = true;
            }
        }
    }
    reset_simulation();
    play_physics_.reset();
    // Native plugins (ADR-0192): Play runs the "player" plugins like `gamut run`, loaded fresh so
    // a rebuilt library is picked up. The editor copies are unloaded meanwhile: a library loaded
    // twice shares its globals, and the plugin would keep the host pointer of the wrong copy.
    if (editor_plugins_) {
        editor_plugins_.reset();
        plugins_suspended_ = true;
    }
    play_plugins_.reset();
    play_plugin_statuses_.clear();
    if (project_) {
        play_plugins_ = std::make_unique<plugin::PluginManager>(
            plugin::HostOptions{.target = "player", .shadow_dir = project_->root() / ".gamut" / "cache" / "plugins"});
        play_plugins_->load_directory(project_->root() / "plugins");
        for (const auto& st : play_plugins_->statuses())
            if (st.state == plugin::State::Failed || st.state == plugin::State::Rejected || st.state == plugin::State::Skipped)
                notify(std::format("Plugin {} {}: {}", st.name, plugin::to_string(st.state), st.error), true);
    }
    {
        physics::PhysicsSettings ps;
        ps.jobs = &workers();
        if (project_) std::copy(project_->settings().physics_layer_matrix.begin(), project_->settings().physics_layer_matrix.end(), ps.layer_matrix);
        if (project_) ps.decomposition_cache = project_->root() / ".gamut" / "cache" / "collision"; // ADR-0705
        if (auto pw = physics::PhysicsWorld::create(ps)) play_physics_ = std::move(pw).value();
        else notify("physics disabled: " + pw.error().message, true);
        if (play_physics_ && db_) play_physics_->set_mesh_provider(assets::collision_mesh_provider(*db_));
    }
    if (db_) {
        script::HostOptions so;
        so.assets_root = db_->assets_dir();
        so.watch_files = seed == 0; // captures need the scripts they were recorded with
        so.trace_graphs = true;     // the Graph Editor highlights running nodes (ADR-0060)
        so.procedural_mesh_data = procedural_graph_settings().mesh_data; // procgen.evaluate Mesh Surface (ADR-2701)
        so.random_seed = seed;
        so.debugger = true; // breakpoints and stepping in the Script Debugger panel (ADR-0106)
        make_play_cvars();
        so.cvars = play_cvars_.get(); // ADR-1564
        if (project_) {
            so.input_map = project_->settings().input;
            so.save_version = project_->settings().save_version;
            so.default_locale = project_->settings().default_locale;
            so.start_locale = play_locale_;
            so.physics_layer_names = project_->settings().physics_layer_names;
            so.script_api = project_->settings().script_api;
            so.save_directory = project_->dev_save_directory();
            so.project_root = project_->root();
            so.bridge_launcher = [project = &*project_, saves = so.save_directory](std::string_view name) {
                return project::bridge_launch(*project, name, saves);
            };
        }
        // Scene transitions while playing replace only the play copy; the authored scene and
        // its path stay as they are, and Stop returns to it.
        if (play_plugins_ && !play_plugins_->function_names().empty()) {
            so.plugin_call = [pm = play_plugins_.get()](std::string_view name, std::string_view args) { return pm->call(name, args); };
            so.plugin_has = [pm = play_plugins_.get()](std::string_view name) { return pm->has_function(name); };
        }
        so.on_scene_loaded = [this](scene::Scene& s, std::string_view path) {
            if (play_physics_) play_physics_->clear();
            if (auto* a = audio()) {
                // As in the player: the new scene keeps volumes and mutes, and gets the mix's effects.
                audio::Mix m = pre_play_mix_;
                for (std::size_t i = 0; i < audio::kBusCount; ++i) {
                    m.buses[i].volume = a->bus_volume(static_cast<audio::Bus>(i));
                    m.buses[i].muted = a->bus_muted(static_cast<audio::Bus>(i));
                }
                a->stop_all();
                audio::apply_mix(*a, m);
            }
            notify("Play: scene changed to " + std::string(path));
            // The hosted session follows: in-editor and remote clients load it too (ADR-0259).
            if (play_server_ && play_scripts_)
                if (auto st = play_server_->travel(s, path, play_scripts_->scene_params()); !st.ok())
                    notify("level travel: " + st.error().message, true);
        };
        if (auto host = script::ScriptHost::create(so)) {
            play_scripts_ = std::move(host).value();
            play_scripts_->set_current_scene(scene_path_);
            apply_debugger_to_play();
            script::add_script_systems(sim_, *play_scripts_);
        } else {
            notify("scripts disabled: " + host.error().message, true);
        }
    }
    if (play_physics_) physics::add_physics_systems(sim_, *play_physics_);
    play_animation_ = std::make_unique<animation::AnimationSystem>(
        animation::AnimationSettings{.provider = db_ ? assets::animation_provider(*db_) : animation::SetProvider{},
                                     .controllers = db_ ? animation::directory_loader(db_->assets_dir()) : animation::ControllerLoader{},
                                     .sheets = db_ ? assets::sprite_sheet_provider(*db_) : animation::SheetProvider{},
                                     .jobs = &workers(),
                                     .ground = play_physics_ ? runtime::physics_ground_probe(*play_physics_) : animation::GroundProbe{}});
    animation::add_animation_systems(sim_, *play_animation_);
    if (!tilemaps_) tilemaps_ = std::make_unique<tilemap::TilemapSystem>();
    tilemap::add_tilemap_systems(sim_, *tilemaps_);
    if (!terrains_) terrains_ = std::make_unique<terrain::TerrainSystem>();
    terrain::add_terrain_systems(sim_, *terrains_);
    play_particles_ = std::make_unique<particles::ParticleSystem>(particles::ParticleSettings{
        .jobs = &workers(),
        .collider = play_physics_ ? runtime::physics_particle_collider(*play_physics_) : particles::ParticleCollider{},
        .update_graphs = db_ ? particles::particle_graph_directory_loader(db_->assets_dir()) : particles::ParticleGraphLoader{}});
    particles::add_particle_systems(sim_, *play_particles_);
    play_navigation_ = std::make_unique<navigation::NavigationSystem>();
    navigation::add_navigation_systems(sim_, *play_navigation_);
    play_embodiment_ = std::make_unique<embody::Embodiment>();
    embody::add_embody_systems(sim_, *play_embodiment_);
    play_ai_ = std::make_unique<ai::AiSystem>(db_ ? ai::directory_loader(db_->assets_dir()) : ai::TreeLoader{});
    ai::add_ai_systems(sim_, *play_ai_);
    procgen::add_procgen_systems(sim_);
    if (!procedural_graphs_) procedural_graphs_ = std::make_unique<procgen::ProceduralGraphSystem>(procedural_graph_settings());
    procgen::add_procedural_graph_systems(sim_, *procedural_graphs_);
    traffic::add_traffic_systems(sim_, db_ ? traffic::directory_loader(db_->assets_dir()) : traffic::NetworkLoader{});
    play_sequencer_ = std::make_unique<sequencer::SequencerSystem>(db_ ? sequencer::directory_loader(db_->assets_dir()) : sequencer::SequenceLoader{});
    sequencer::add_sequencer_systems(sim_, *play_sequencer_);
    if (auto* a = audio()) {
        // The mixer's settings survive Play (stop_all clears bus effects) and come back on Stop.
        pre_play_mix_ = audio::capture_mix(*a);
        a->stop_all();
        audio::apply_mix(*a, pre_play_mix_);
        audio::add_audio_systems(sim_, *a);
    }
    if (play_plugins_) play_plugins_->attach(sim_); // after the engine's own systems, as in the player
    if (networked) {
        if (auto st = start_hosting(); !st.ok()) {
            notify("cannot host: " + st.error().message, true);
            play_server_.reset();
            play_scene_.reset();
            reset_simulation();
            play_scripts_.reset();
            play_cvars_.reset();
            play_physics_.reset();
            play_animation_.reset();
            play_particles_.reset();
            play_navigation_.reset();
            play_embodiment_.reset();
            play_ai_.reset();
            play_sequencer_.reset();
            play_plugins_.reset();
            if (plugins_suspended_) {
                plugins_suspended_ = false;
                reload_plugins();
            }
            return;
        }
    }
    if (play_server_) start_editor_clients();
    route_input();
    focus_viewport_ = true;
    play_state_ = PlayState::Playing;
    if (play_server_ && !play_clients_.empty())
        notify(std::format("Hosting on UDP port {} with {} in-editor client{} - View switches between players", net_settings_.port,
                           play_clients_.size(), play_clients_.size() == 1 ? "" : "s"));
    else if (play_server_)
        notify(std::format("Hosting on UDP port {} ({}) - others join with: {}", net_settings_.port,
                           server_key_.empty() ? "insecure" : "encrypted", join_command()));
    else
        notify("Playing - changes made now are discarded on Stop");
}

audio::Mix Editor::project_audio_mix() const {
    if (!project_) return {};
    const json::Value* v = project_->settings().extra.find("audio");
    if (!v) return {};
    auto m = audio::mix_from_json(*v);
    return m ? *m : audio::Mix{};
}

Status Editor::save_audio_mix_to_project() {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project is open");
    if (!audio_) return make_error(ErrorCode::InvalidArgument, "audio is not running");
    const json::Value v = audio::mix_to_json(audio::capture_mix(*audio_));
    auto& extra = project_->settings().extra;
    if (v.as_object().empty()) {
        if (extra.is_object()) std::erase_if(extra.as_object(), [](const auto& kv) { return kv.first == "audio"; });
    } else {
        extra.set("audio", v);
    }
    return project_->save();
}

audio::AudioEngine* Editor::audio() {
    if (!audio_ && !audio_failed_ && db_) {
        audio::EngineOptions o;
        o.assets_root = db_->assets_dir();
        o.null_device = audio::audio_disabled_by_env();
        if (auto a = audio::AudioEngine::create(o)) {
            audio_ = std::move(a).value();
            audio::apply_mix(*audio_, project_audio_mix()); // gamut.project "audio" (ADR-0458)
        } else {
            audio_failed_ = true;
            notify("audio disabled: " + a.error().message, true);
        }
    }
    return audio_.get();
}

jobs::JobSystem& Editor::workers() {
    if (!jobs_) jobs_ = std::make_unique<jobs::JobSystem>(0);
    return *jobs_;
}

void Editor::reset_simulation() {
    // Systems capture the script host by reference, so the simulation is rebuilt (not just reset)
    // whenever the host changes.
    sim_ = gameplay::Simulation();
    gameplay::add_builtin_systems(sim_);
    gameui::add_ui_systems(sim_);
    sim_.input = game_input_override_ ? game_input_override_ : input_.get();
}

void Editor::set_game_input_override(gameplay::InputSource* input) {
    game_input_override_ = input;
    route_input();
}

void Editor::pause() {
    if (play_state_ == PlayState::Playing) play_state_ = PlayState::Paused;
}

bool Editor::can_step_frame() const noexcept {
    return play_state_ == PlayState::Paused && play_scene_ && !play_server_ && play_clients_.empty() && !debug_stopped() &&
           !(replay_ && (replay_->done() || replay_->diverged()));
}

bool Editor::step_frame() {
    if (!can_step_frame()) return false;
    // One fixed step of game time; the time scale does not apply to a single step.
    const float saved = play_time_scale_;
    play_time_scale_ = 1.0f;
    tick_play(sim_.fixed_dt());
    play_time_scale_ = saved;
    if (play_state_ == PlayState::Playing) play_state_ = PlayState::Paused;
    return true;
}

void Editor::set_play_time_scale(float scale) {
    if (!(scale == scale)) scale = 1.0f; // NaN
    scale = std::clamp(scale, 0.05f, 4.0f);
    if (scale == play_time_scale_) return;
    play_time_scale_ = scale;
    save_play_settings();
}

bool Editor::set_play_locale(std::string code) {
    if (code == play_locale_) return true;
    if (play_scripts_ && play_state_ != PlayState::Editing && !play_scripts_->set_locale(code)) return false;
    play_locale_ = std::move(code);
    save_play_settings();
    return true;
}

std::vector<std::string> Editor::project_locales() const {
    std::vector<std::string> out;
    if (!db_) return out;
    const fs::Path dir = db_->assets_dir() / std::string(gameui::kLocalizationFolder);
    for (const std::string& rel : fs::list_files(dir)) {
        const fs::Path p(rel);
        if (rel.find('/') == std::string::npos && p.extension().string() == gameui::kStringTableExtension)
            out.push_back(p.stem().string());
    }
    std::ranges::sort(out);
    return out;
}

float Editor::effective_play_time_scale() const noexcept {
    return (play_server_ || !play_clients_.empty()) ? 1.0f : play_time_scale_;
}

void Editor::stop() {
    if (play_state_ == PlayState::Editing) return;
    if (debug_stopped()) {
        // A script is stopped mid-call on this stack: let it finish, then stop (Editor::frame).
        debug_stop_after_resume_ = true;
        debug_resume(script::StepAction::Continue);
        return;
    }
    if (recording_ && play_scene_ && !recording_->frames.empty()) {
        recording_->finish(*play_scene_);
        if (project_) {
            const auto now = std::chrono::system_clock::now();
            const std::string stem = scene_path_.empty() ? std::string("scene") : std::filesystem::path(scene_path_).stem().string();
            auto path = project_->root() / ".gamut" / "captures" /
                        std::format("{}-{:%Y%m%d-%H%M%S}.vcapture", stem, std::chrono::floor<std::chrono::seconds>(now));
            for (int i = 2; std::filesystem::exists(path); ++i)
                path.replace_filename(std::format("{}-{:%Y%m%d-%H%M%S}-{}.vcapture", stem,
                                                  std::chrono::floor<std::chrono::seconds>(now), i));
            if (auto st = recording_->save(path); st) {
                last_capture_ = path;
                notify(std::format("Saved capture {} ({} frames)", path.filename().string(), recording_->frames.size()));
            } else {
                notify("cannot save capture: " + st.error().message, true);
            }
        }
    }
    recording_.reset();
    replay_.reset();
    replay_capture_.reset();
    stop_editor_clients();
    if (play_server_) {
        play_server_->shutdown(sim_.time().time); // joined players see "server shutting down"
        play_server_.reset();
    }
    play_scene_.reset();
    reset_simulation();
    play_scripts_.reset();
    play_cvars_.reset(); // what the game declared goes with it (ADR-1564)
    play_physics_.reset();
    play_animation_.reset();
    play_particles_.reset();
    play_navigation_.reset();
    play_embodiment_.reset();
    play_ai_.reset();
    play_sequencer_.reset();
    if (play_plugins_) { // after the scripts and systems that call into it
        play_plugin_statuses_ = play_plugins_->statuses();
        play_plugins_.reset();
    }
    if (audio_) {
        audio_->stop_all();
        audio::apply_mix(*audio_, pre_play_mix_);
    }
    if (input_) input_->set_enabled(false);
    play_state_ = PlayState::Editing;
    if (plugins_suspended_) {
        plugins_suspended_ = false;
        reload_plugins();
    }
    pending_before_.clear();
    pending_dirty_ = false;
    prune_selection();
    notify("Stopped - scene restored");
}

std::vector<std::string> Editor::unsaved_documents() const {
    std::vector<std::string> out;
    if (!project_) return out;
    const auto named = [](const std::string& path, const char* untitled) { return path.empty() ? std::string(untitled) : path; };
    if (dirty()) out.push_back(prefab_stage_ ? "prefab " + named(scene_path_, "(untitled)") : named(scene_path_, "the untitled scene"));
    if (prefab_stage_ && prefab_stage_->undo.dirty())
        out.push_back(named(prefab_stage_->scene_path, "the untitled scene") + " (set aside while editing the prefab)");
    if (prefab_stage_)
        for (const auto& l : prefab_stage_->parents)
            if (l.undo.dirty()) out.push_back("prefab " + l.path + " (set aside while editing " + prefab_stage_->path + ")");
    if (const std::size_t n = modified_script_count(); n > 0) out.push_back(std::format("{} script{}", n, n == 1 ? "" : "s"));
    if (graph_dirty_) out.push_back("graph " + named(graph_path_, "(untitled)"));
    if (seq_doc_ && seq_dirty_) out.push_back("sequence " + named(seq_path_, "(untitled)"));
    if (dt_dirty_) out.push_back("data table " + named(dt_path_, "(untitled)"));
    if (cv_dirty_) out.push_back("curve " + named(cv_path_, "(untitled)"));
    if (ctrl_doc_ && ctrl_doc_->dirty) out.push_back("controller " + named(ctrl_doc_->path, "(untitled)"));
    if (bt_doc_ && bt_doc_->dirty()) out.push_back("behaviour tree " + named(bt_doc_->asset_path(), "(untitled)"));
    return out;
}

Status Editor::save_unsaved_documents() {
    if (graph_dirty_) GAMUT_TRY_STATUS(save_graph());
    if (seq_doc_ && seq_dirty_) GAMUT_TRY_STATUS(save_sequence());
    if (dt_dirty_) GAMUT_TRY_STATUS(save_data_table());
    if (cv_dirty_) GAMUT_TRY_STATUS(save_curve());
    if (ctrl_doc_ && ctrl_doc_->dirty) GAMUT_TRY_STATUS(save_controller());
    if (bt_doc_ && bt_doc_->dirty()) GAMUT_TRY_STATUS(save_behavior_tree());
    // Back out through prefabs set aside with unsaved edits (ADR-1518), saving each on the way,
    // and to the scene when it has unsaved edits too.
    while (prefab_stage_ && (prefab_stage_->undo.dirty() || prefab_parents_dirty())) GAMUT_TRY_STATUS(close_prefab(true));
    if (dirty()) {
        if (prefab_stage_) GAMUT_TRY_STATUS(save_prefab());
        else {
            if (scene_path_.empty()) GAMUT_TRY_STATUS(save_scene_as("scenes/untitled"));
            else GAMUT_TRY_STATUS(save_scene());
        }
    }
    return save_all_scripts();
}

bool Editor::request_quit() {
    if (!has_unsaved_work()) {
        quit_confirmed_ = true;
        return true;
    }
    pending_action_ = Pending::Quit;
    return false;
}

// ---- rendering -----------------------------------------------------------------------------------------

Status Editor::ensure_viewport(std::uint32_t w, std::uint32_t h) {
    if (viewport_tex_ && w == viewport_w_ && h == viewport_h_) return {};
    if (viewport_tex_) gpu_.device().destroy(viewport_tex_);
    rhi::TextureDesc d;
    d.name = "editor_viewport";
    d.format = rhi::Format::RGBA8_UNORM;
    d.width = w;
    d.height = h;
    d.usage = rhi::TextureUsageSampled | rhi::TextureUsageColorTarget;
    auto t = gpu_.device().create_texture(d);
    if (!t) return std::move(t).error();
    viewport_tex_ = t.value();
    viewport_w_ = w;
    viewport_h_ = h;
    return {};
}

Editor::GridSettings Editor::clamp_grid(GridSettings g) noexcept {
    if (!std::isfinite(g.spacing)) g.spacing = 1.0f;
    if (!std::isfinite(g.half_size)) g.half_size = 20.0f;
    g.spacing = std::clamp(g.spacing, 0.01f, 100.0f);
    g.half_size = std::clamp(g.half_size, g.spacing, 5000.0f);
    g.half_size = std::min(g.half_size, g.spacing * kMaxGridCells * 0.5f);
    for (float* v : {&g.origin.x, &g.origin.y, &g.origin.z}) *v = std::isfinite(*v) ? std::clamp(*v, -1e6f, 1e6f) : 0.0f;
    // ADR-1639: a unit rotation; anything non-finite or degenerate is level.
    const math::Quat q = g.rotation;
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (!std::isfinite(n) || n < 1e-6f) g.rotation = {};
    else g.rotation = {q.x / n, q.y / n, q.z / n, q.w / n};
    return g;
}

std::optional<math::Mat4> Editor::grid_frame(const GridSettings& g) noexcept {
    const math::Quat q = g.rotation;
    if (std::abs(std::abs(q.w) - 1.0f) < 1e-6f) return std::nullopt; // level (q or -q identity)
    return math::Mat4::trs(g.origin, q, {1, 1, 1});
}

math::Vec3 Editor::grid_center(const GridSettings& g, math::Vec3 target) noexcept {
    return grid_center(g, target, render::SceneRenderer::GridPlane::XZ);
}

const char* Editor::grid_plane_name(GridSettings::Plane p) noexcept {
    switch (p) {
    case GridSettings::Plane::Auto: return "Auto";
    case GridSettings::Plane::Ground: return "Ground (XZ)";
    case GridSettings::Plane::Front: return "Front (XY)";
    case GridSettings::Plane::Side: return "Side (YZ)";
    }
    return "Auto";
}

render::SceneRenderer::GridPlane Editor::resolve_grid_plane(GridSettings::Plane p, ViewportView view) noexcept {
    using GP = render::SceneRenderer::GridPlane;
    switch (p) {
    case GridSettings::Plane::Ground: return GP::XZ;
    case GridSettings::Plane::Front: return GP::XY;
    case GridSettings::Plane::Side: return GP::YZ;
    case GridSettings::Plane::Auto: break;
    }
    if (view == ViewportView::Front || view == ViewportView::Back) return GP::XY;
    if (view == ViewportView::Left || view == ViewportView::Right) return GP::YZ;
    return GP::XZ;
}

math::Vec3 Editor::grid_center(const GridSettings& g, math::Vec3 target, render::SceneRenderer::GridPlane plane) noexcept {
    const float s = g.spacing > 0 ? g.spacing : 1.0f;
    // Whole cells away from the origin, so the lines keep crossing at it (ADR-1543).
    const auto snap = [s](float v, float o) { return std::isfinite(v) ? o + std::round((v - o) / s) * s : o; };
    const math::Vec3 o = g.origin;
    using GP = render::SceneRenderer::GridPlane;
    if (plane == GP::XY) return {snap(target.x, o.x), snap(target.y, o.y), o.z};
    if (plane == GP::YZ) return {o.x, snap(target.y, o.y), snap(target.z, o.z)};
    return {snap(target.x, o.x), o.y, snap(target.z, o.z)};
}

void Editor::set_grid(GridSettings g) {
    grid_ = clamp_grid(g);
    save_preferences();
}

bool Editor::grid_to_selection() {
    prune_selection();
    if (selection_.empty()) return false;
    Scene& s = active_scene();
    const Entity e = s.find(selection_.back());
    if (e.is_null()) return false;
    GridSettings g = grid_;
    g.origin = s.world_matrix(e).transform_point({0, 0, 0});
    set_grid(g);
    notify(std::format("Grid passes through ({:g}, {:g}, {:g})", static_cast<double>(grid_.origin.x), static_cast<double>(grid_.origin.y),
                       static_cast<double>(grid_.origin.z)));
    return true;
}

bool Editor::tilt_grid_to_selection() {
    prune_selection();
    if (selection_.empty()) return false;
    Scene& s = active_scene();
    const Entity e = s.find(selection_.back());
    if (e.is_null()) return false;
    math::Vec3 pos, scale;
    math::Quat rot;
    math::decompose(s.world_matrix(e), pos, rot, scale);
    GridSettings g = grid_;
    g.origin = pos;
    g.rotation = rot;
    set_grid(g);
    const auto* nm = s.world().get<Name>(e);
    const std::string who = nm ? nm->value : std::string("the selection");
    notify(grid_frame(grid_) ? std::format("Grid tilted to {}", who) : std::format("Grid through {} (it is level)", who));
    return true;
}

void Editor::level_grid() {
    GridSettings g = grid_;
    g.rotation = {};
    set_grid(g);
}

void Editor::match_snap_to_grid() {
    gizmo_.steps.translate = grid_.spacing;
    save_preferences();
    notify(std::format("Move snaps to the {:g} m grid", static_cast<double>(grid_.spacing)));
}

const std::vector<navigation::DebugLine>& Editor::traffic_overlay_lines() {
    traffic_scratch_.clear();
    Scene& s = active_scene();
    const auto append = [&](const traffic::LaneGraph& g, const math::Mat4& to_world, double time,
                            const std::vector<traffic::SignalState>* state = nullptr) {
        for (const traffic::OverlayLine& l : traffic::lane_overlay_lines(g, to_world, time, state))
            traffic_scratch_.push_back({l.a, l.b, l.color});
    };
    // Play: the running network, lights in their current colours.
    if (const auto* tw = s.world().resource<traffic::TrafficWorld>(); tw && tw->graph) {
        const math::Mat4 m = !tw->frame.is_null() && s.world().alive(tw->frame) ? s.world_matrix(tw->frame) : math::Mat4::identity();
        append(*tw->graph, m, tw->time, &tw->signal_state);
        return traffic_scratch_;
    }
    // Editing: what Play would build from each TrafficNetwork (ADR-1437).
    const traffic::NetworkLoader loader = db_ ? traffic::directory_loader(db_->assets_dir()) : traffic::NetworkLoader{};
    std::vector<TrafficPreview> kept;
    s.world().each<traffic::TrafficNetworkComponent>([&](Entity e, const traffic::TrafficNetworkComponent& c) {
        const auto* id = s.world().get<scene::Id>(e);
        if (!id) return;
        TrafficPreview p;
        for (TrafficPreview& old : traffic_previews_)
            if (old.entity == id->uuid) p = std::move(old);
        p.entity = id->uuid;
        std::string fields = std::format("{}|{}|{}|{}|{}|{}|{}|{}", c.network, c.columns, c.rows, c.block, c.lanes,
                                         c.speed_limit, c.left_hand, c.green);
        // Roads drawn as splines (ADR-1710): rebuild when any of them moves or changes.
        if (c.network.empty() && traffic::has_spline_roads(s, e)) {
            const auto net = traffic::spline_road_network(s, e);
            fields += net ? json::stringify(traffic::road_network_to_json(*net), false) : net.error().message;
        }
        std::string text;
        const bool reread = !c.network.empty() && (p.frames-- <= 0 || fields != p.fields);
        if (reread) {
            p.frames = 60;
            if (loader)
                if (auto t = loader(c.network)) text = std::move(*t);
        }
        if (fields != p.fields || (reread && text != p.network) || (!p.graph && p.error.empty())) {
            p.fields = fields;
            p.network = text;
            p.graph.reset();
            auto net = traffic::authored_road_network(s, e, c, loader);
            if (net) {
                p.error.clear();
                p.graph = std::make_shared<const traffic::LaneGraph>(traffic::build_lane_graph(*net, traffic::authored_lane_settings(c)));
            } else if (p.error != net.error().message) {
                p.error = net.error().message;
                notify("Traffic Lanes: " + p.error, true);
            }
        }
        if (p.graph) append(*p.graph, s.world_matrix(e), -1.0);
        kept.push_back(std::move(p));
    });
    traffic_previews_ = std::move(kept);
    return traffic_scratch_;
}

void Editor::draw_overlays_3d(render::SceneRenderer& r) {
    Scene& s = active_scene();
    if (play_state_ == PlayState::Editing && grid_.visible) {
        const auto plane = resolve_grid_plane(grid_.plane, camera_.view);
        if (const auto frame = grid_frame(grid_)) {
            // ADR-1639: tilted, laid out in the grid's own frame (the origin is its local zero).
            GridSettings local = grid_;
            local.origin = {};
            const math::Vec3 c = grid_.follow_camera ? grid_center(local, math::inverse(*frame).transform_point(camera_.target), plane)
                                                     : math::Vec3{};
            r.grid(grid_.half_size, grid_.spacing, {0.35f, 0.36f, 0.4f, 1}, c, plane, &*frame);
        } else {
            r.grid(grid_.half_size, grid_.spacing, {0.35f, 0.36f, 0.4f, 1},
                   grid_.follow_camera ? grid_center(grid_, camera_.target, plane) : grid_.origin, plane);
        }
    }
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        if (e.is_null()) continue;
        const math::Mat4 m = s.world_matrix(e);
        // A post-process volume shows its real shape (a sphere as three circles, ADR-1063).
        const auto* pv = s.world().get<gameplay::PostProcessVolumeComponent>(e);
        if (pv && !pv->global && !s.world().has<MeshRendererComponent>(e)) {
            outline_scratch_.clear();
            (void)gameplay::post_volume_outline(*pv, m, outline_scratch_);
            for (const auto& [a, b] : outline_scratch_) r.line(a, b, {1.0f, 0.55f, 0.1f, 1});
            // ADR-1364: the outer edge of the fade, dimmer.
            outline_scratch_.clear();
            (void)gameplay::post_volume_blend_outline(*pv, m, outline_scratch_);
            for (const auto& [a, b] : outline_scratch_) r.line(a, b, {1.0f, 0.55f, 0.1f, 0.35f});
        } else if (const auto* vol = s.world().get<procgen::ProceduralVolumeComponent>(e);
                   vol && !s.world().has<MeshRendererComponent>(e)) {
            // A Procedural Volume shows its box or ellipsoid (ADR-2688).
            outline_scratch_.clear();
            (void)procgen::procedural_volume_outline(*vol, m, outline_scratch_);
            for (const auto& [a, b] : outline_scratch_)
                r.line(a, b, {0.35f, 0.85f, 0.45f, 1});
        } else {
            const math::Aabb local = entity_bounds(e, nullptr);
            // Oriented box: transform the 8 corners and draw the 12 edges.
            math::Vec3 c[8];
            for (int i = 0; i < 8; ++i)
                c[i] = m.transform_point({(i & 1) ? local.max.x : local.min.x, (i & 2) ? local.max.y : local.min.y,
                                          (i & 4) ? local.max.z : local.min.z});
            static constexpr int kEdges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3},
                                                  {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
            for (const auto& edge : kEdges) r.line(c[edge[0]], c[edge[1]], {1.0f, 0.55f, 0.1f, 1});
        }
        for (const auto& l : behaviour_guides(e, false)) r.line(l.a, l.b, l.color);
        // Area light: its rectangle and a short arrow along the lit side.
        if (const auto* l = s.world().get<LightComponent>(e); l && l->type == LightComponent::Type::Area) {
            const float hw = l->width * 0.5f, hh = l->height * 0.5f;
            const math::Vec3 q[4] = {m.transform_point({-hw, -hh, 0}), m.transform_point({hw, -hh, 0}), m.transform_point({hw, hh, 0}),
                                     m.transform_point({-hw, hh, 0})};
            const math::Color yellow{1.0f, 0.9f, 0.3f, 1};
            for (int i = 0; i < 4; ++i) r.line(q[i], q[(i + 1) % 4], yellow);
            r.line(q[0], q[2], yellow);
            r.line(q[1], q[3], yellow);
            const math::Vec3 o = m.transform_point({}), dir = math::normalize(m.transform_vector({0, 0, -1}));
            r.line(o, o + dir * std::max(0.5f, std::min(hw, hh)), yellow);
        }
    }
    if (show_bounds_) {
        bounds_scratch_.clear();
        (void)bounds_lines(bounds_scratch_);
        for (const auto& [a, b] : bounds_scratch_) r.line(a, b, {0.35f, 0.85f, 1.0f, 0.9f});
    }
    draw_terrain_overlay(r);
    draw_hair_brush_overlay(r); // ADR-2313
    // ADR-0901: with the overlay off, the selected entities' colliders are still drawn.
    collect_collider_lines(s);
    for (const auto& l : collider_scratch_) r.line(l.a, l.b, l.color);
    collect_plugin_gizmo_lines(s); // gamut.editor.2 gizmos for the selection (ADR-0966)
    for (const auto& l : plugin_gizmo_scratch_) r.line(l.a, l.b, l.color);
    if (show_navmesh_) {
        navigation::NavigationSystem* nav = play_state_ == PlayState::Editing ? nullptr : play_navigation_.get();
        if (!nav) {
            if (!edit_navigation_) edit_navigation_ = std::make_unique<navigation::NavigationSystem>();
            nav = edit_navigation_.get();
            // Rebuilds only when static colliders (or NavMeshSurface settings) changed.
            if (auto st = nav->ensure_built(s); !st) notify(st.error().message, true);
        } else if (!nav->valid()) {
            (void)nav->ensure_built(s);
        }
        nav_scratch_.clear();
        nav->debug_lines(nav_scratch_);
        for (const auto& l : nav_scratch_) r.line(l.a, l.b, l.color);
    }
    if (show_traffic_)
        for (const auto& l : traffic_overlay_lines()) r.line(l.a, l.b, l.color);
    // Navigation panel path test (ADR-0570): the path in magenta, raised a little above the
    // navmesh so it reads over it, with crosses at both ends.
    if (nav_path_.from != nav_path_.to) {
        const math::Color c = nav_path_.found ? (nav_path_.partial ? math::Color{1, 0.6f, 0.1f, 1} : math::Color{1, 0.2f, 0.9f, 1})
                                              : math::Color{1, 0.2f, 0.2f, 1};
        const math::Vec3 up{0, 0.08f, 0};
        for (std::size_t i = 1; i < nav_path_.points.size(); ++i) r.line(nav_path_.points[i - 1] + up, nav_path_.points[i] + up, c);
        for (const math::Vec3 p : {nav_path_.from, nav_path_.to}) {
            r.line(p + math::Vec3{-0.3f, 0.08f, 0}, p + math::Vec3{0.3f, 0.08f, 0}, c);
            r.line(p + math::Vec3{0, 0.08f, -0.3f}, p + math::Vec3{0, 0.08f, 0.3f}, c);
            r.line(p, p + math::Vec3{0, 1.0f, 0}, c);
        }
    }
    if (show_ik_)
        for (const auto& [a, b] : ik_overlay_lines()) r.line(a, b, {0.3f, 0.9f, 1.0f, 1});
    if (show_bones_ || show_weights_) {
        // Skeleton overlays of the selected characters (ADR-0208); the Skeleton card's selected
        // bone is highlighted and, with weights on, its skin weights are drawn as coloured ticks.
        std::string highlight;
        if (skeleton_card_.selected >= 0 && static_cast<std::size_t>(skeleton_card_.selected) < skeleton_card_.info.bones.size())
            highlight = skeleton_card_.info.bones[static_cast<std::size_t>(skeleton_card_.selected)].name;
        for (const Uuid& u : selection_) {
            const Entity e = s.find(u);
            if (e.is_null()) continue;
            if (show_bones_)
                for (const auto& l : skeleton_overlay_lines(e, highlight)) r.line(l.a, l.b, l.color);
            if (show_weights_ && !highlight.empty())
                for (const auto& p : weight_overlay_points(e, highlight)) {
                    if (p.weight <= 0.0f) continue;
                    constexpr float k = 0.004f;
                    r.line(p.position - math::Vec3{k, 0, 0}, p.position + math::Vec3{k, 0, 0}, p.color);
                    r.line(p.position - math::Vec3{0, k, 0}, p.position + math::Vec3{0, k, 0}, p.color);
                }
        }
    }
    if (show_ai_ && play_ai_ && play_state_ != PlayState::Editing) {
        ai_scratch_.clear();
        play_ai_->debug_lines(s, ai_scratch_);
        for (const auto& l : ai_scratch_) r.line(l.a, l.b, l.color);
    }
}

std::vector<std::pair<math::Vec3, math::Vec3>> Editor::ik_overlay_lines() {
    std::vector<std::pair<math::Vec3, math::Vec3>> out;
    Scene& s = active_scene();
    const auto emit = [&](math::Vec3 a, math::Vec3 b) { out.emplace_back(a, b); };
    animation::ik_lines(s, emit);
    if (play_state_ != PlayState::Editing) animation::foot_placement_lines(s, emit);
    return out;
}

void Editor::draw_overlays_2d(render::SpriteBatch& b) {
    Scene& s = active_scene();
    const float px = 1.0f / std::max(last_cam2d_.pixels_per_unit * last_cam2d_.zoom, 0.001f);
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        if (e.is_null()) continue;
        const math::Aabb local = entity_bounds(e, nullptr);
        const math::Mat4 m = s.world_matrix(e);
        const math::Vec3 a = m.transform_point({local.min.x, local.min.y, 0});
        const math::Vec3 bq = m.transform_point({local.max.x, local.min.y, 0});
        const math::Vec3 c = m.transform_point({local.max.x, local.max.y, 0});
        const math::Vec3 d = m.transform_point({local.min.x, local.max.y, 0});
        const math::Color orange{1.0f, 0.55f, 0.1f, 1};
        b.draw_line({a.x, a.y}, {bq.x, bq.y}, 2 * px, orange, 1000);
        b.draw_line({bq.x, bq.y}, {c.x, c.y}, 2 * px, orange, 1000);
        b.draw_line({c.x, c.y}, {d.x, d.y}, 2 * px, orange, 1000);
        b.draw_line({d.x, d.y}, {a.x, a.y}, 2 * px, orange, 1000);
        for (const auto& l : behaviour_guides(e, true)) b.draw_line({l.a.x, l.a.y}, {l.b.x, l.b.y}, 1.5f * px, l.color, 1000);
        // 2D light reach (radius circle) and, for spots, the outer cone edges.
        if (const auto* l = s.world().get<gameplay::Light2DComponent>(e); l && l->type != gameplay::Light2DComponent::Type::Global) {
            const math::Vec3 o = m.transform_point({});
            const math::Vec3 ax = m.transform_vector({1, 0, 0}), ay = m.transform_vector({0, 1, 0});
            const float r = l->radius * std::max(std::hypot(ax.x, ax.y), std::hypot(ay.x, ay.y));
            const math::Color yellow{1.0f, 0.9f, 0.3f, 0.8f};
            constexpr int kSegments = 48;
            for (int i = 0; i < kSegments; ++i) {
                const float t0 = 6.2831853f * static_cast<float>(i) / kSegments, t1 = 6.2831853f * static_cast<float>(i + 1) / kSegments;
                b.draw_line({o.x + r * std::cos(t0), o.y + r * std::sin(t0)}, {o.x + r * std::cos(t1), o.y + r * std::sin(t1)}, 1.5f * px,
                            yellow, 1000);
            }
            if (l->type == gameplay::Light2DComponent::Type::Spot) {
                const float base = std::atan2(-ay.y, -ay.x), outer = math::radians(l->outer_angle_degrees);
                for (const float a2 : {base - outer, base + outer})
                    b.draw_line({o.x, o.y}, {o.x + r * std::cos(a2), o.y + r * std::sin(a2)}, 1.5f * px, yellow, 1000);
            }
        }
    }
    draw_tile_overlay(b, px);
    collect_collider_lines(s);
    for (const auto& l : collider_scratch_) b.draw_line({l.a.x, l.a.y}, {l.b.x, l.b.y}, 1.5f * px, l.color, 999);
}

std::size_t Editor::bounds_lines(std::vector<std::pair<math::Vec3, math::Vec3>>& out) {
    Scene& s = active_scene();
    std::size_t boxes = 0;
    s.world().each<WorldTransform>([&](Entity e, const WorldTransform& wt) {
        if (is_editor_hidden(e)) return;
        if (const auto* mr = s.world().get<MeshRendererComponent>(e); mr && !mr->visible) return;
        bool drawn = false;
        const math::Aabb local = entity_bounds(e, &drawn);
        if (!drawn) return;
        // World-axis box around the transformed corners, as Unreal draws bounds.
        math::Vec3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
        for (int i = 0; i < 8; ++i) {
            const math::Vec3 p = wt.matrix.transform_point(
                {(i & 1) ? local.max.x : local.min.x, (i & 2) ? local.max.y : local.min.y, (i & 4) ? local.max.z : local.min.z});
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
        math::Vec3 c[8];
        for (int i = 0; i < 8; ++i) c[i] = {(i & 1) ? hi.x : lo.x, (i & 2) ? hi.y : lo.y, (i & 4) ? hi.z : lo.z};
        static constexpr int kEdges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
        for (const auto& edge : kEdges) out.emplace_back(c[edge[0]], c[edge[1]]);
        ++boxes;
    });
    return boxes;
}

void Editor::collect_collider_lines(Scene& s) {
    collider_scratch_.clear();
    if (show_colliders_) {
        physics::collider_lines(s, collider_scratch_, {}, collider_meshes());
        add_center_of_mass_marks(s);
        return;
    }
    for (const Uuid& u : selection_)
        if (const Entity e = s.find(u); !e.is_null()) physics::collider_lines(s, collider_scratch_, e, collider_meshes());
    add_center_of_mass_marks(s);
}

void Editor::add_center_of_mass_marks(Scene& s) {
    // A small cross along the principal axes at each selected dynamic body's centre of mass (ADR-1507).
    constexpr math::Color kMark{1.0f, 0.85f, 0.1f, 1.0f};
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        if (e.is_null()) continue;
        const auto m = body_mass_properties(e);
        if (!m || !m->dynamic) continue;
        constexpr float kHalf = 0.15f;
        for (const math::Vec3 axis : {math::Vec3{1, 0, 0}, math::Vec3{0, 1, 0}, math::Vec3{0, 0, 1}}) {
            const math::Vec3 d = m->principal_axes.rotate(axis) * kHalf;
            collider_scratch_.push_back({m->center_of_mass - d, m->center_of_mass + d, kMark});
        }
    }
}

void Editor::apply_quality() {
    render::RenderSettings settings = render::RenderSettings::preset(quality_);
    if (project_ && project_->settings().render_scale > 0.0f) settings.render_scale = project_->settings().render_scale;
    settings.debug_view = debug_view_;
    settings.texel_density_target = texel_density_target_;
    view_->renderer().set_settings(settings);
    view_->renderer().reset_adaptation();
    ++render_settings_revision_; // extra viewports copy the new settings (ADR-1065)
}

bool Editor::reference_view_active() const {
    if (!reference_view_ || play_state_ != PlayState::Editing || camera_.orthographic()) return false;
    return runtime::scene_view_mode(const_cast<Editor*>(this)->active_scene()) == runtime::ViewMode::ThreeD;
}

void Editor::set_debug_view(render::DebugView view) {
    if (debug_view_ == view) return;
    debug_view_ = view;
    apply_quality();
}

void Editor::set_texel_density_target(float texels_per_metre) {
    if (!std::isfinite(texels_per_metre)) return;
    texels_per_metre = std::clamp(texels_per_metre, 1.0f, 16384.0f);
    if (texels_per_metre == texel_density_target_) return;
    texel_density_target_ = texels_per_metre;
    apply_quality();
    save_preferences();
}

Result<render::OverdrawStats> Editor::read_overdraw() { return view_->renderer().read_overdraw(); }

render::QualityTier Editor::auto_quality_tier() const {
    render::DeviceProfile profile;
    const auto& caps = gpu_.device().capabilities();
    profile.gpu = caps.driver_name;
    profile.compute = caps.compute;
    profile.ram_mb = platform::Platform::system_ram_mb();
    profile.cpu_cores = std::thread::hardware_concurrency();
    return render::classify_device(profile, render::QualityTier::High).tier;
}

std::string Editor::quality_label() const {
    const std::string tier(render::quality_tier_label(quality_));
    return quality_auto_ ? "Auto (" + tier + ")" : tier;
}

Status Editor::set_quality_auto() {
    quality_auto_ = true;
    quality_ = auto_quality_tier();
    apply_quality();
    if (!project_) return {};
    project_->settings().render_quality = "auto";
    GAMUT_TRY_STATUS(project_->save());
    notify("Rendering quality: Auto (" + std::string(render::quality_tier_label(quality_)) + " on this computer)");
    return {};
}

Status Editor::set_quality(render::QualityTier tier) {
    quality_ = tier;
    quality_auto_ = false;
    apply_quality();
    if (!project_) return {};
    project_->settings().render_quality = std::string(render::quality_tier_name(tier));
    GAMUT_TRY_STATUS(project_->save());
    notify(std::string("Rendering quality: ") + std::string(render::quality_tier_label(tier)));
    return {};
}

Status Editor::apply_texture_preview() {
    if (!db_) return {};
    std::shared_ptr<assets::ShippedTextures> next;
    if (texture_preview_ != "off") {
        auto created = assets::ShippedTextures::create(*db_, texture_preview_);
        if (!created) {
            texture_preview_ = "off";
            return std::move(created).error();
        }
        next = std::move(created).value();
    }
    shipped_ = next;
    db_->set_shipped_preview(next);
    if (imports_) {
        // The preview's first encode of each texture runs on the import workers (ADR-2610): after
        // every import, and for the whole project now, so the viewport finds the shipped form in
        // the export cache instead of block-compressing it on the main thread when it loads it.
        // Sharing the object also shares its per-asset memo, so the loader's lookup is immediate.
        if (next) {
            imports_->set_after_import([next](const assets::AssetRecord& r, const fs::Path& cooked) {
                if (auto p = next->shipped_path(r, cooked); !p)
                    GAMUT_LOG_WARN("assets", "texture preview of {}: {}", r.path, p.error().message);
            });
            (void)imports_->enqueue_all(); // up-to-date assets finish at once, after the hook
        } else {
            imports_->set_after_import(nullptr);
        }
    }
    if (cache_) cache_->clear();
    if (thumbnails_) thumbnails_->clear();
    return {};
}

Status Editor::set_texture_preview(std::string_view target) {
    if (target != "off" && target != "desktop")
        return make_error(ErrorCode::InvalidArgument, "texture preview must be off or desktop");
    if (target == texture_preview_) return {};
    const std::string previous = texture_preview_;
    texture_preview_ = std::string(target);
    if (auto st = apply_texture_preview(); !st) {
        texture_preview_ = previous;
        (void)apply_texture_preview();
        return st;
    }
    if (!project_) return {};
    project_->settings().preview_textures = texture_preview_;
    GAMUT_TRY_STATUS(project_->save());
    notify(texture_preview_ == "off" ? std::string("Texture preview: cooked textures")
                                     : "Texture preview: as shipped for " + texture_preview_ +
                                           " (first use encodes; later exports reuse the cache)");
    return {};
}

const gameplay::InputMap* Editor::input_map() const noexcept {
    return project_ ? &project_->settings().input : nullptr;
}

Status Editor::set_input_map(gameplay::InputMap map) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    auto parsed = gameplay::InputMap::from_json(map.to_json()); // names, duplicates, syntax
    if (!parsed) return parsed.error();
    for (const auto& a : map.actions)
        if (a.name.empty()) return make_error(ErrorCode::InvalidArgument, "input action names cannot be empty");
    const auto problems =
        map.validate([](std::string_view k) { return platform::key_from_name(k) != platform::Key::Unknown; });
    if (!problems.empty()) return make_error(ErrorCode::InvalidArgument, problems.front());
    gameplay::InputMap previous = project_->settings().input;
    project_->settings().input = map;
    if (auto st = project_->save(); !st) {
        project_->settings().input = std::move(previous);
        return st;
    }
    if (play_scripts_) play_scripts_->set_input_map(std::move(map));
    return {};
}

void Editor::begin_binding_capture(std::string action, bool negative) {
    capture_action_ = std::move(action);
    capture_negative_ = negative;
}

bool Editor::capture_from(const gameplay::InputSource& input) {
    if (capture_action_.empty() || !project_) return false;
    if (input.key_pressed("Escape")) {
        capture_action_.clear();
        return true;
    }
    static const std::vector<std::string> keys = [] {
        std::vector<std::string> k;
        for (auto i = 1u; i < static_cast<unsigned>(platform::Key::Count); ++i) {
            const auto key = static_cast<platform::Key>(i);
            if (key != platform::Key::Escape) k.emplace_back(platform::key_name(key));
        }
        return k;
    }();
    const auto binding = gameplay::capture_binding(input, keys);
    if (!binding) return false;
    gameplay::InputMap map = project_->settings().input;
    for (auto& a : map.actions) {
        if (a.name != capture_action_) continue;
        auto& list = capture_negative_ ? a.negative : a.positive;
        if (std::find(list.begin(), list.end(), *binding) == list.end()) list.push_back(*binding);
    }
    const std::string text = gameplay::binding_to_string(*binding);
    if (auto st = set_input_map(std::move(map)); !st) input_error_ = st.error().message;
    else notify("Bound " + text + " to " + capture_action_);
    capture_action_.clear();
    return true;
}

const render::SceneStats& Editor::render_stats() const { return view_->renderer().stats(); }
const render::RenderSettings& Editor::viewport_render_settings() const { return view_->renderer().settings(); }

Status Editor::render(rhi::CommandBuffer& cmd) {
    GAMUT_PROFILE_SCOPE("editor.render");
    if (!project_ || !cache_) return {};
    // Before the viewport, whose layout of the scene's UI for its own size must come last.
    GAMUT_TRY_STATUS(render_ui_editor(cmd));
    GAMUT_TRY_STATUS(render_character_preview(cmd));
    GAMUT_TRY_STATUS(render_material_preview(cmd)); // ADR-1060
    GAMUT_TRY_STATUS(render_hair_preview(cmd));     // ADR-2314
    const bool sized = game_view_sized() && viewport_w_ > 0; // the viewport panel picked the size
    const std::uint32_t w = forced_w_ && !sized ? forced_w_ : viewport_w_;
    const std::uint32_t h = forced_h_ && !sized ? forced_h_ : viewport_h_;
    if (w == 0 || h == 0) return {};
    GAMUT_TRY_STATUS(ensure_viewport(w, h));
    Scene& s = active_scene();
    s.update_transforms();
    runtime::SceneViewOptions opt;
    const bool game_camera = play_state_ != PlayState::Editing;
    const render::Camera3D cam3 = camera_.camera3d();
    last_cam2d_ = camera_.camera2d(static_cast<float>(h));
    if (!game_camera) {
        opt.camera_3d = &cam3;
        opt.camera_2d = &last_cam2d_;
        opt.overlay_3d = [this](render::SceneRenderer& r) { draw_overlays_3d(r); };
        opt.overlay_2d = [this](render::SpriteBatch& b) { draw_overlays_2d(b); };
    }
    {
        // Device simulator (ADR-1155): the game UI sees the simulated device's safe insets.
        const DeviceInsets in = sized ? game_view_device_insets() : DeviceInsets{};
        gameui::set_safe_insets(s, {in.left, in.top, in.right, in.bottom});
    }
    HiddenDrawables hidden; // editor-only hide, restored when this frame is recorded
    hide_editor_hidden(hidden);
    // Per-draw Frame Debugger (ADR-1156): record the viewport's draws while the panel is open.
    const bool record_draws = show_frame_debugger_;
    if (record_draws) {
        rhi::DrawCaptureDesc cap;
        if (frame_debug_draw_) {
            cap.stop_pass = frame_debug_pass_;
            cap.stop_after = *frame_debug_draw_;
        }
        gpu_.device().begin_draw_capture(std::move(cap));
    }
    if (reference_view_active()) {
        if (record_draws) (void)gpu_.device().end_draw_capture();
        GAMUT_TRY_STATUS(render_reference_view(cmd, s, w, h));
        GAMUT_TRY_STATUS(render_extra_viewports(cmd));
        return {};
    }
    auto stats = view_->render(cmd, s, *cache_, viewport_tex_, w, h, opt);
    if (record_draws) {
        rhi::DrawCapture drawn = gpu_.device().end_draw_capture();
        if (!frame_draws_frozen_) frame_draws_ = std::move(drawn);
    }
    if (!stats) return std::move(stats).error();
    last_view_stats_ = *stats;
    GAMUT_TRY_STATUS(render_extra_viewports(cmd)); // ADR-1065
    if (thumbnails_ && db_ && thumbnail_budget_ > 0) {
        GAMUT_PROFILE_SCOPE("editor.thumbnails");
        auto n = thumbnails_->render_pending(cmd, *cache_, *db_, thumbnail_budget_);
        if (!n) return std::move(n).error();
    }
    return {};
}

std::optional<Thumbnail> Editor::asset_thumbnail(const Uuid& asset) {
    if (!thumbnails_ || !db_ || !cache_) return std::nullopt;
    const assets::AssetRecord* rec = db_->find(asset);
    if (!rec) return std::nullopt;
    return thumbnails_->get(*rec, *cache_, *db_);
}

void Editor::set_asset_view(bool grid, float size) noexcept {
    asset_grid_ = grid;
    asset_tile_size_ = std::clamp(size, 32.0f, 256.0f);
}

physics::CollisionMeshCache* Editor::collider_meshes() {
    // Play mode uses the session's cache (its bodies were built from it); edit mode keeps its own.
    if (play_physics_ && play_scene_) return &play_physics_->mesh_cache();
    if (collider_meshes_db_ != db_.get()) {
        collider_meshes_.invalidate();
        collider_meshes_.set_provider(db_ ? assets::collision_mesh_provider(*db_) : physics::CollisionMeshProvider{});
        collider_meshes_db_ = db_.get();
    }
    return &collider_meshes_;
}

} // namespace gamut::editor
