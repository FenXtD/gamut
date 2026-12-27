// SPDX-License-Identifier: Apache-2.0
// Gamut Editor executable.
//   gamut_editor [project-folder]
//   gamut_editor --new <folder> [--template 3d|2d|empty|empty2d|nocode|nocode3d|horror|firstperson|bodycam|simulation|multiplayer] [--name "My Game"]
// Automation (CI, screenshots, docs):
//   --frames N        exit after N frames
//   --screenshot PNG  write the final frame
//   --profile JSON    write the frame profiler summary (frame times, top scopes) on exit
//   --play            enter play mode after opening the project
//   --show WINDOW     open a window after opening (input-actions, network, asset-store, ...)
//   --host            enter play mode as a listen server (--port, default 27960)
//   --clients N       with --host: also simulate N (0-3) players inside the editor
//   --view N          with --clients: show player N (0 = host, 1..N = in-editor clients)
//   --view NAME       3D viewport projection: perspective, top, front, left, ...
//   --select NAME     select an entity by name after opening
//   --data-dir DIR    use DIR instead of the user data directory (recent list, layout)
//   --safe-mode       open projects in safe mode (ADR-0101)
//   --demo FILE       play a timeline of Studio actions (ADR-0396, gamut/editor/demo_script.hpp)
//   --record PATH     write every shown frame as raw RGBA8 to PATH (a file or a fifo read by ffmpeg)
#include "gamut/core/profiler.hpp"
#include "gamut/core/build_info.hpp"
#include "gamut/core/cli.hpp"
#include "gamut/core/crash.hpp"
#include "gamut/player/player.hpp"
#include "gamut/core/log.hpp"
#include "gamut/editor/demo_script.hpp"
#include "gamut/editor/editor.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/platform/platform.hpp"
#include "gamut/render/image.hpp"

#include <imgui.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>

using namespace gamut;

namespace {
bool g_interactive = false; // no --frames: a person started the Studio and should see why it stopped

int fail(const char* what, const Error& e) {
    std::fprintf(stderr, "gamut_editor: %s: %s\n", what, e.message.c_str());
    return 1;
}

// A failure before the Studio's window works: also show a dialog, because a Studio started from a
// file manager has no visible stderr.
int fail_startup(const char* stage, const Error& e) {
    const int code = fail(stage, e);
    if (g_interactive) (void)platform::Platform::show_error_box("Gamut Studio", editor::startup_error_text(stage, e));
    return code;
}

// The GPU device stopped working (see rhi::DeviceHealth): keep the user's unsaved edits in the
// autosave slot, which the next session offers to recover, and exit instead of spinning.
int device_lost(editor::Editor& ed, const rhi::Device& dev) {
    const std::string reason = dev.lost_reason();
    const std::string saved = ed.save_for_fatal_error(reason);
    std::fprintf(stderr, "gamut_editor: %s; %s\n", reason.c_str(), saved.c_str());
    (void)platform::Platform::show_error_box("Gamut Editor", reason + "\n\n" + saved + ".");
    return 3;
}
} // namespace

int main(int argc, char** argv) {
    platform::Platform::attach_parent_console(); // GUI subsystem on Windows (ADR-0433)
    cli::Parser args("gamut_editor", "Gamut Editor");
    args.positional("project", "project folder to open")
        .option("new", "create a project in this folder, then open it")
        .option("template", "template for --new (3d, 2d, empty, empty2d, nocode, nocode3d, horror, firstperson, bodycam, simulation, multiplayer)", "3d")
        .option("name", "project name for --new (default: folder name)")
        .option("frames", "exit after N frames (0 = run until closed)", "0")
        .option("screenshot", "write the last frame to this PNG")
        .option("profile", "write the frame profiler summary (last 300 frames) to this JSON file on exit")
        .option("width", "window width", "1600")
        .option("height", "window height", "900")
        .option("data-dir", "override the user data directory")
        .option("layout", "workspace layout: default, level-design, animation, scripting, debugging")
        .option("page", "launcher page to show when no project opens: new, recent, samples, learn")
        .option("select", "select the entity with this name after opening")
        .option("view", "3D viewport projection (perspective, top, bottom, front, back, left, right), or with --clients the viewed player (0 = host)")
        .option("search", "type this into the Hierarchy search after opening")
        .option("quality", "rendering quality for this run: low, medium, high or ultra (not saved to the project)")
        .option("ui-scale", "interface size for this run, e.g. 1.3 (default: the saved size, else 115 %)")
        .option("tool", "transform gizmo tool: move, rotate or scale (append -local for local space)", "move")
        .option("asset-search", "type this into the Assets search after opening")
        .option("asset-grid", "Assets panel view: thumbnail grid with tiles of N pixels, or -1 for the list (0 = default grid)", "0")
        .option("show", "open a window after opening: input-actions, network, profiler, problems, export, report-problem, about, add-menu, add-component, "
                        "console, crash-notice, command-palette, animation, getting-started, help, history, project-settings, asset-store, character-creator, a .vbt asset path, "
                        "animation-preview (selected entity), animation-edit[:<layer>] (its controller editor), material-editor (selected entity's material)")
        .option("lesson", "start a lesson after opening: 2d or 3d (Getting Started > lessons)")
        .option("lesson-steps", "with --lesson: do this many steps with their buttons first", "0")
        .option("graph", "open this visual script (path relative to assets/) in the Graph Editor")
        .option("port", "UDP port for --host", "27960")
        .flag("host", "enter play mode as a listen server after opening")
        .option("clients", "with --host: players simulated inside the editor (0-3)", "0")
        .option("demo", "play this timeline of Studio actions (lesson, step, play, key, ...; ADR-0396)")
        .option("demo-assets", "folder the demo's import paths are relative to (default: the demo file's folder)")
        .option("record", "write every frame as raw RGBA8 to this file or fifo (fixed 60 fps clock)")
        .option("record-every", "with --record: keep one frame in N (2 = 30 fps)", "1")
        .flag("play", "enter play mode after opening")
        .flag("intro", "play the logo reveal on the start screen even in --frames runs")
        .flag("renderdoc", "load RenderDoc for GPU frame capture (same as the preference; ADR-0979)")
        .flag("safe-mode", "open projects in safe mode: no startup scene, editor scripts, asset import, thumbnails, "
                           "automatic check, autosave restore or play mode");
    if (auto st = args.parse(argc, argv); !st) {
        std::fprintf(stderr, "%s\n%s", st.error().message.c_str(), args.help().c_str());
        return 2;
    }
    if (args.help_requested()) {
        std::fputs(args.help().c_str(), stdout);
        return 0;
    }
    const auto max_frames = static_cast<std::uint64_t>(args.get_number("frames", 0));
    g_interactive = max_frames == 0 && !args.has("screenshot") && !args.has("demo");
    const fs::Path data_dir = args.has("data-dir") ? fs::Path(args.get("data-dir")) : fs::user_data_dir();
    std::error_code ec;
    std::filesystem::create_directories(data_dir, ec);
    // Crash reports and a session log (ADR-0072). --data-dir keeps them beside the other data so
    // automated runs never touch the user's folder; GAMUT_DIAGNOSTICS_DIR overrides both.
    crash::Options crash_options;
    crash_options.app = "gamut_editor";
    if (const char* env = std::getenv("GAMUT_DIAGNOSTICS_DIR"); !(env && *env) && args.has("data-dir"))
        crash_options.directory = data_dir / "diagnostics";
    auto crash_session = crash::Session::start(crash_options);
    if (!crash_session)
        std::fprintf(stderr, "gamut_editor: warning: crash reporting is off: %s\n", crash_session.error().message.c_str());

    auto plat = platform::Platform::create({});
    if (!plat) return fail_startup("platform", plat.error());
    platform::WindowDesc wd;
    wd.title = "Gamut Editor";
    wd.width = static_cast<int>(args.get_number("width", 1600));
    wd.height = static_cast<int>(args.get_number("height", 900));
    wd.maximized = max_frames == 0;
    auto window = plat.value()->create_window(wd);
    if (!window) return fail_startup("window", window.error());
    if (auto st = player::apply_window_icon(*window.value(), player::default_icon_png()); !st)
        GAMUT_LOG_WARN("editor", "window icon: {}", st.error().message);
    // RenderDoc hooks the graphics API as the device is created, so it is connected first
    // (ADR-0979): already in the process when Studio was launched from RenderDoc, or loaded
    // when the preference, --renderdoc or GAMUT_RENDERDOC=1 asks for it.
    const char* rd_env = std::getenv("GAMUT_RENDERDOC");
    const bool want_renderdoc = args.has("renderdoc") || (rd_env && std::string_view(rd_env) == "1") ||
                                editor::Editor::renderdoc_preference(data_dir / "studio_preferences.json");
    auto gpu_capture = std::make_shared<platform::GpuCapture>(platform::GpuCapture::connect(
        want_renderdoc ? platform::GpuCaptureLoad::Load : platform::GpuCaptureLoad::AttachOnly));
    if (gpu_capture->available()) GAMUT_LOG_INFO("editor", "GPU capture: {}", gpu_capture->status());
    else if (want_renderdoc) GAMUT_LOG_WARN("editor", "GPU capture: {}", gpu_capture->status());
    auto device = rhi::Device::create({});
    if (!device) return fail_startup("gpu", device.error());
    auto& dev = *device.value();
    if (auto st = dev.attach_window(*window.value()); !st) return fail_startup("swapchain", st.error());
    GAMUT_LOG_INFO("editor", "Gamut Editor {} on {} ({})", build::version(), dev.capabilities().driver_name,
                    plat.value()->video_driver());
    auto gpu = render::GpuContext::create(dev);
    if (!gpu) return fail_startup("renderer", gpu.error());

    ui::UiOptions uo;
    uo.ini_path = (data_dir / "editor_layout.ini").string();
    auto ui =
        ui::UiContext::create(*gpu.value(), rhi::Format::RGBA8_UNORM, plat.value().get(), window.value().get(), uo);
    if (!ui) return fail_startup("ui", ui.error());

    editor::EditorOptions eo;
    eo.recent_file = data_dir / "recent_projects.json";
    // Large by default: comfortable to read and easy to click for people new to the Studio.
    eo.default_ui_scale = 1.15f;
    eo.safe_mode = args.has("safe-mode");
    if (crash_session) {
        eo.diagnostics_dir = crash_session.value()->directory();
        eo.previous_session_crashed = crash_session.value()->previous_session_ended_unexpectedly();
    }
    {
        // Release archives put samples/ beside bin/, so an unpacked download finds them with no setup.
        const char* env = std::getenv("GAMUT_SAMPLES_DIR");
        fs::Path source_samples;
#ifdef GAMUT_SOURCE_SAMPLES_DIR
        source_samples = GAMUT_SOURCE_SAMPLES_DIR;
#endif
        eo.samples_dir = editor::find_samples_dir(fs::executable_dir(), env ? env : "", source_samples);
    }
    auto ed_r = editor::Editor::create(*gpu.value(), *ui.value(), plat.value().get(), window.value().get(), eo);
    if (!ed_r) return fail_startup("editor", ed_r.error());
    auto& ed = *ed_r.value();
    ed.set_gpu_capture(gpu_capture);
    if (args.has("ui-scale")) ed.set_ui_scale(static_cast<float>(args.get_number("ui-scale", 1.15)));
    if (args.has("page")) {
        const std::string page = args.get("page");
        if (page == "new")
            ed.set_launcher_page(editor::LauncherPage::New);
        else if (page == "recent")
            ed.set_launcher_page(editor::LauncherPage::Recent);
        else if (page == "samples")
            ed.set_launcher_page(editor::LauncherPage::Samples);
        else if (page == "learn")
            ed.set_launcher_page(editor::LauncherPage::Learn);
    }
    if (g_interactive || args.has("intro")) ed.play_intro();
    // On the launcher, --template picks the New Project card (handy for screenshots and docs).
    if (!args.has("new") && args.has("template")) {
        const std::string t = args.get("template");
        ed.set_new_project_template(t);
    }

    if (args.has("new")) {
        const fs::Path dir = args.get("new");
        const std::string name = args.has("name") ? args.get("name") : dir.filename().string();
        if (auto st = ed.create_project(dir, name, args.get("template")); !st.ok())
            return fail_startup("create project", st.error());
    } else if (const std::string p = args.get("project"); !p.empty()) {
        if (auto st = ed.open_project(p); !st.ok()) return fail_startup("open project", st.error());
    }
    if (args.has("quality")) {
        const auto tier = render::parse_quality_tier(args.get("quality"));
        if (!tier) return fail_startup("quality", make_error(ErrorCode::InvalidArgument, "unknown quality '" + args.get("quality") + "'"));
        ed.override_quality(*tier);
    }
    if (args.has("layout")) {
        const std::string want = args.get("layout");
        for (int i = 0; i < static_cast<int>(editor::Layout::Count); ++i) {
            std::string id = editor::layout_name(static_cast<editor::Layout>(i));
            std::ranges::transform(id, id.begin(),
                                   [](char c) { return c == ' ' ? '-' : static_cast<char>(std::tolower(c)); });
            if (id == want) ed.apply_layout(static_cast<editor::Layout>(i));
        }
    }
    if (args.has("search")) ed.set_hierarchy_filter(args.get("search"));
    if (args.has("select") && ed.has_project()) {
        const auto e = ed.edit_scene().find_by_name(args.get("select"));
        if (!e.is_null()) {
            ed.select(e);
            ed.frame_selected();
        }
    }
    {
        std::string tool = args.get("tool");
        auto& g = ed.gizmo_settings();
        if (tool.ends_with("-local")) {
            g.space = editor::gizmo::Space::Local;
            tool.resize(tool.size() - 6);
        }
        if (tool == "move")
            g.mode = editor::gizmo::Mode::Translate;
        else if (tool == "rotate")
            g.mode = editor::gizmo::Mode::Rotate;
        else if (tool == "scale")
            g.mode = editor::gizmo::Mode::Scale;
        else
            std::fprintf(stderr, "gamut_editor: unknown tool '%s' (move, rotate, scale)\n", tool.c_str());
    }
    if (args.has("lesson")) {
        const std::string l = args.get("lesson");
        if (l != "2d" && l != "3d") std::fprintf(stderr, "gamut_editor: unknown lesson '%s' (2d, 3d)\n", l.c_str());
        else if (ed.start_lesson(l == "2d" ? editor::Lesson::First2D : editor::Lesson::First3D))
            for (int i = 0, n = static_cast<int>(args.get_number("lesson-steps", 0)); i < n && i < 5; ++i) ed.run_lesson_step();
    }
    if (args.has("asset-search")) ed.set_asset_filter(args.get("asset-search"));
    // --view takes a projection name; a number is the viewed player of a --host --clients session.
    const bool view_is_player = args.has("view") && !args.get("view").empty() && std::isdigit(static_cast<unsigned char>(args.get("view")[0]));
    if (args.has("view") && !view_is_player) {
        const std::string want = args.get("view");
        bool known = false;
        for (int i = 0; i < static_cast<int>(editor::ViewportView::Count); ++i) {
            std::string name = editor::viewport_view_name(static_cast<editor::ViewportView>(i));
            for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (name == want) {
                ed.set_viewport_view(static_cast<editor::ViewportView>(i));
                known = true;
            }
        }
        if (!known) std::fprintf(stderr, "unknown --view '%s'\n", want.c_str());
    }
    if (const double tile = args.get_number("asset-grid", 0); tile > 0)
        ed.set_asset_view(true, static_cast<float>(tile));
    else if (tile < 0)
        ed.set_asset_view(false, ed.asset_tile_size());
    if (args.has("show")) {
        if (args.get("show") == "input-actions")
            ed.set_show_input_actions(true);
        else if (args.get("show") == "network")
            ed.set_show_network(true);
        else if (args.get("show") == "profiler")
            ed.set_show_profiler(true);
        else if (args.get("show") == "export") {
            ed.wait_for_project_check();
            ed.open_export_dialog();
            ed.wait_for_project_check();
        } else if (args.get("show") == "problems") {
            ed.wait_for_project_check(); // so a screenshot shows the result
            ed.show_panel(editor::Panel::Problems);
        }
        else if (args.get("show") == "report-problem")
            ed.open_diagnostics_dialog();
        else if (args.get("show") == "add-component")
            ed.open_add_component();
        else if (args.get("show") == "console")
            ed.focus_console();
        else if (args.get("show") == "add-menu")
            ed.open_add_menu();
        else if (args.get("show") == "about")
            ed.open_about_dialog();
        else if (args.get("show") == "crash-notice")
            ed.set_crash_notice(true);
        else if (args.get("show") == "animation")
            ed.show_panel(editor::Panel::Animation); // opened and brought in front of its dock tabs
        else if (args.get("show") == "getting-started")
            ed.show_panel(editor::Panel::GettingStarted);
        else if (args.get("show") == "help")
            ed.open_help();
        else if (args.get("show") == "history")
            ed.show_panel(editor::Panel::History);
        else if (args.get("show") == "asset-store")
            ed.show_panel(editor::Panel::AssetStore);
        else if (args.get("show") == "character-creator")
            ed.show_panel(editor::Panel::CharacterCreator);
        else if (args.get("show").ends_with(".vbt")) {
            if (auto st = ed.open_behavior_tree_path(args.get("show")); !st.ok()) std::fprintf(stderr, "%s\n", st.error().message.c_str());
        }
        else if (args.get("show") == "project-settings")
            ed.show_panel(editor::Panel::ProjectSettings);
        else if (args.get("show") == "animation-edit" || args.get("show").starts_with("animation-edit:")) {
            // The controller editor (ADR-0488); "animation-edit:<n>" shows layer n (0-based, ADR-0489).
            ed.show_animation_tab(true);
            const std::string v = args.get("show");
            if (const auto colon = v.find(':'); colon != std::string::npos)
                ed.select_controller_layer(std::atoi(v.c_str() + colon + 1));
        }
        else if (args.get("show") == "animation-preview") {
            // The Animation window previewing the selected entity's controller in the edit scene.
            ed.show_panel(editor::Panel::Animation);
            const auto e = ed.selection().empty() ? scene::kNullEntity : ed.edit_scene().find(ed.selection().back());
            if (!ed.begin_animation_preview(e))
                std::fprintf(stderr,
                             "gamut_editor: --show animation-preview needs --select <entity with an Animator>\n");
        } else if (args.get("show") == "command-palette")
            ed.open_command_palette();
        else if (args.get("show") == "material-editor") {
            const auto* mr = ed.selection().empty() ? nullptr
                                                    : ed.edit_scene().world().get<scene::MeshRendererComponent>(
                                                          ed.edit_scene().find(ed.selection().back()));
            if (mr && !mr->material_asset.is_nil())
                ed.open_material_editor(mr->material_asset);
            else
                std::fprintf(stderr, "gamut_editor: --show material-editor needs --select <entity with a material>\n");
        } else
            std::fprintf(stderr, "gamut_editor: unknown window '%s' for --show\n", args.get("show").c_str());
    }
    if (args.has("graph") && ed.has_project()) {
        const auto* rec = ed.assets() ? ed.assets()->find_path(args.get("graph")) : nullptr;
        if (!rec)
            std::fprintf(stderr, "gamut_editor: no asset '%s' for --graph\n", args.get("graph").c_str());
        else if (auto st = ed.open_graph_editor(rec->uuid); !st.ok())
            return fail("graph", st.error());
    }
    if (args.has("host") && ed.has_project()) {
        editor::NetPlaySettings ns = ed.net_settings();
        ns.port = static_cast<std::uint16_t>(args.get_number("port", net::kDefaultPort));
        ns.editor_clients = static_cast<std::uint16_t>(std::clamp(args.get_number("clients", 0), 0.0, 64.0));
        if (auto st = ed.set_net_settings(ns); !st.ok()) return fail("network settings", st.error());
        ed.play_host();
        if (!ed.play_server()) return fail("host", make_error(ErrorCode::InvalidArgument, "could not host (see log)"));
        if (view_is_player) ed.set_view_peer(static_cast<std::size_t>(std::clamp(args.get_number("view", 0), 0.0, 64.0)));
    } else if (args.has("play") && ed.has_project()) {
        ed.play();
    }

    std::unique_ptr<editor::DemoDirector> demo;
    if (args.has("demo")) {
        auto text = fs::read_text(fs::Path(args.get("demo")));
        if (!text) return fail("demo", text.error());
        auto actions = editor::parse_demo_script(*text);
        if (!actions) return fail("demo", actions.error());
        demo = std::make_unique<editor::DemoDirector>(std::move(actions).value());
        // `import` paths are relative to --demo-assets, else to the demo file's folder (ADR-0490).
        demo->set_asset_dir(args.has("demo-assets") ? args.get("demo-assets")
                                                    : std::filesystem::path(args.get("demo")).parent_path().string());
    }
    std::FILE* record = nullptr;
    if (args.has("record")) {
        record = std::fopen(args.get("record").c_str(), "wb");
        if (!record) return fail("record", make_error(ErrorCode::IoError, "cannot open " + args.get("record")));
    }
    const auto record_every = static_cast<std::uint64_t>(std::max(1.0, args.get_number("record-every", 1)));
    const bool fixed_clock = demo || record;
    ed.set_play_interpolation(max_frames == 0 && !fixed_clock); // ADR-0432: real-time play only
    std::uint64_t demo_frames = 0, clock_frames = 0;
    std::vector<std::uint8_t> record_pixels;

    rhi::TextureHandle frame;
    std::uint32_t fw = 0, fh = 0;
    double last = platform::Platform::seconds();
    // Redraw policy (ADR-0503). Runs with a frame count, a demo or a recording draw every frame
    // so tests, videos and screenshots are unchanged.
    const bool throttle_allowed = max_frames == 0 && !fixed_clock;
    bool window_focused = true, window_minimized = false;
    std::uint64_t idle_waits = 0;
    double last_input = last;
    int exit_code = 0;
    enum class Step { Drawn, Skipped, Quit, Abort };
    // One complete Studio frame. It also runs nested inside a script call stopped at a
    // breakpoint (ADR-0106), so it must not depend on the outer loop's state.
    const auto run_frame = [&](bool last_frame) -> Step {
        {
            // Files dropped on the window in one gesture arrive together; import them as a batch.
            std::vector<std::filesystem::path> dropped;
            for (const auto& ev : plat.value()->poll_events()) {
                if (ev.type == platform::EventType::FileDropped && !ev.path.empty()) dropped.emplace_back(ev.path);
                if (ev.type == platform::EventType::WindowFocusGained) window_focused = true;
                if (ev.type == platform::EventType::WindowFocusLost) window_focused = false;
                if (ev.type == platform::EventType::WindowMinimized) window_minimized = true;
                if (ev.type == platform::EventType::WindowRestored) window_minimized = false;
            }
            if (plat.value()->last_poll_event_count() > 0) last_input = platform::Platform::seconds();
            if (!dropped.empty() && !ed.debug_stopped()) (void)ed.import_files(dropped);
        }
        if (plat.value()->quit_requested() && !ed.quit_confirmed()) {
            if (!ed.request_quit()) plat.value()->cancel_quit();
        }
        if (plat.value()->quit_requested() && ed.quit_confirmed()) return Step::Quit;
        const double now = platform::Platform::seconds();
        const float dt = max_frames || fixed_clock ? 1.0f / 60.0f : static_cast<float>(now - last);
        last = now;

        bool demo_quit = false;
        if (demo && !ed.debug_stopped()) demo_quit = !demo->update(ed, static_cast<float>(demo_frames++) / 60.0f);
        if (demo_quit) return Step::Quit;
        ui.value()->new_frame(dt);
        ed.frame(dt);
        if (demo) demo->draw_pointer(static_cast<float>(demo_frames ? demo_frames - 1 : 0) / 60.0f);
        if (demo) demo->end_frame();

        auto cmd = dev.begin_commands();
        std::uint32_t sw = 0, sh = 0;
        rhi::TextureHandle swap = cmd.acquire_swapchain(*window.value(), sw, sh);
        if (auto st = ed.render(cmd); !st.ok()) GAMUT_LOG_ERROR("editor", "viewport: {}", st.error().message);
        if (!swap) {
            // Minimised: still finish the UI frame so ImGui state stays consistent.
            (void)ui.value()->prepare(cmd);
            cmd.submit();
            if (dev.lost()) {
                exit_code = device_lost(ed, dev);
                return Step::Abort;
            }
            return Step::Skipped;
        }
        if (!frame || fw != sw || fh != sh) {
            if (frame) dev.destroy(frame);
            rhi::TextureDesc d;
            d.name = "editor_frame";
            d.format = rhi::Format::RGBA8_UNORM;
            d.width = fw = sw;
            d.height = fh = sh;
            d.usage = rhi::TextureUsageColorTarget | rhi::TextureUsageSampled;
            auto t = dev.create_texture(d);
            if (!t) {
                exit_code = fail("frame", t.error());
                return Step::Abort;
            }
            frame = t.value();
        }
        if (auto st = ui.value()->render_to(cmd, frame, true, {0.06f, 0.06f, 0.07f, 1}); !st.ok())
            GAMUT_LOG_ERROR("editor", "ui: {}", st.error().message);
        cmd.blit(frame, swap);
        if (last_frame || record)
            cmd.submit_and_wait();
        else
            cmd.submit();
        if (dev.lost()) {
            exit_code = device_lost(ed, dev);
            return Step::Abort;
        }
        return Step::Drawn;
    };
    // Breakpoints: the stop handler ends the interrupted UI frame, runs whole frames until the
    // user resumes (false ends the stop: the window is closing), then starts a fresh UI frame.
    bool aborted = false;
    std::uint64_t nested_frames = 0;
    ed.set_frame_pump({.suspend = [] { ImGui::EndFrame(); },
                       .frame =
                           [&] {
                               // --frames runs never wait at a breakpoint for longer than the run
                               if (aborted || (max_frames && ++nested_frames >= max_frames)) return false;
                               const Step s = run_frame(false);
                               if (s == Step::Abort) aborted = true;
                               return s == Step::Drawn || s == Step::Skipped;
                           },
                       .resume = [&] { ui.value()->new_frame(0); }});
    for (std::uint64_t n = 0;; ++n) {
        const bool last_frame = max_frames && n + 1 >= max_frames;
        if (throttle_allowed && n > 0) {
            const double now = platform::Platform::seconds();
            editor::RedrawInput ri;
            ri.mode = ed.redraw_mode();
            ri.focused = window_focused;
            ri.minimized = window_minimized;
            ri.continuous = ed.wants_continuous_frames() || ed.debug_stopped();
            ri.realtime = ed.play_state() != editor::PlayState::Editing;
            ri.since_input = now - last_input;
            ri.since_frame = now - last;
            if (const double wait = editor::redraw_wait_seconds(ri); wait > 0) {
                (void)plat.value()->wait_for_event(wait);
                ++idle_waits;
            }
        }
        const Step s = run_frame(last_frame);
        if (s == Step::Quit || s == Step::Abort || aborted) break;
        // Recording follows the fixed clock, not the drawn frames: a frame the Studio could not
        // draw (no swapchain image) repeats the last picture, so the video never drifts from the
        // demo timeline or a voice-over laid on it.
        if (record && clock_frames++ % record_every == 0) {
            if (s == Step::Drawn && frame) {
                if (auto px = dev.read_texture(frame); px) {
                    record_pixels = std::move(px).value();
                    for (std::size_t i = 3; i < record_pixels.size(); i += 4) record_pixels[i] = 255;
                }
            }
            if (!record_pixels.empty() && std::fwrite(record_pixels.data(), 1, record_pixels.size(), record) != record_pixels.size()) {
                exit_code = fail("record", make_error(ErrorCode::IoError, "write failed"));
                break;
            }
        }
        if (s == Step::Skipped) continue;
        if (last_frame) {
            if (const std::string path = args.get("screenshot"); !path.empty()) {
                auto px = dev.read_texture(frame);
                if (!px) {
                    exit_code = fail("screenshot", px.error());
                } else {
                    render::Image img{fw, fh, std::move(px).value()};
                    for (std::size_t i = 3; i < img.pixels.size(); i += 4)
                        img.pixels[i] = 255;
                    if (auto st = render::save_png(path, img); !st)
                        exit_code = fail("screenshot", st.error());
                    else
                        GAMUT_LOG_INFO("editor", "wrote {}", path);
                }
            }
            break;
        }
    }
    ed.set_frame_pump({});
    if (const std::string path = args.get("profile"); !path.empty()) {
        std::FILE* f = std::fopen(path.c_str(), "wb");
        const std::string text = profiler::report_json(ed.profiler_report());
        if (!f || std::fwrite(text.data(), 1, text.size(), f) != text.size())
            exit_code = fail("profile", make_error(ErrorCode::IoError, "could not write " + path));
        else
            GAMUT_LOG_INFO("editor", "wrote {}", path);
        if (f) std::fclose(f);
    }
    GAMUT_LOG_INFO("editor", "redraw: {} idle waits ({})", idle_waits, editor::redraw_mode_name(ed.redraw_mode()));
    if (record) std::fclose(record);
    if (demo) ed.set_game_input_override(nullptr);
    dev.wait_idle();
    if (frame) dev.destroy(frame);
    return exit_code;
}
