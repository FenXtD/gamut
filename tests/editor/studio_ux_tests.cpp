// SPDX-License-Identifier: Apache-2.0
// Gamut Studio UX: design tokens (WCAG contrast), typography, and the workspace chrome (toolbar,
// status bar, console counts) driven headlessly on the GPU.
#include "../render/gpu_fixture.hpp"
#include "../assets/skinned_model.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/animation/controller_edit.hpp"
#include "gamut/core/log.hpp"
#include "gamut/editor/demo_script.hpp"
#include "gamut/editor/editor.hpp"
#include "renderdoc_app.h"
#include "gamut/assets/shipped_textures.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/zip.hpp"
#include "gamut/core/json.hpp"
#include "gamut/render/image.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/project/project.hpp"
#include "gamut/sequencer/sequencer.hpp"
#include "gamut/project/characters.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/ui/style.hpp"
#include "gamut/ui/ui.hpp"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <cstring>
#include <optional>
#include <thread>
#include <fstream>
#include <filesystem>
#include <format>
#include <functional>

using namespace gamut;
using gamut::test::gpu;
namespace sfs = std::filesystem;
namespace tk = gamut::ui::tokens;

namespace {

struct Studio {
    std::unique_ptr<ui::UiContext> ui;
    std::unique_ptr<editor::Editor> ed;
    sfs::path dir;
    static constexpr std::uint32_t W = 1280, H = 720;

    bool init(const sfs::path& samples_dir = {}, bool previous_crash = false,
              const std::function<void(editor::EditorOptions&)>& tweak = {}) {
        auto& ctx = *gpu().ctx;
        dir = sfs::temp_directory_path() / ("gamut_ux_" + Uuid::generate().to_string().substr(0, 8));
        sfs::create_directories(dir);
        auto u = ui::UiContext::create(ctx, rhi::Format::RGBA8_UNORM, nullptr, nullptr);
        if (!u) return false;
        ui = std::move(u).value();
        editor::EditorOptions o;
        o.recent_file = dir / "recent.json";
        o.default_project_dir = dir;
        o.samples_dir = samples_dir;
        o.diagnostics_dir = dir / "diagnostics";
        o.previous_session_crashed = previous_crash;
        if (tweak) tweak(o);
        auto e = editor::Editor::create(ctx, *ui, nullptr, nullptr, o);
        if (!e) return false;
        ed = std::move(e).value();
        ed->set_viewport_size_override(320, 180);
        return true;
    }
    void frames(int n, float dt = 1.0f / 60.0f) {
        auto& dev = gpu().ctx->device();
        for (int i = 0; i < n; ++i) {
            ui->new_frame(dt, {static_cast<float>(W), static_cast<float>(H)});
            ed->frame(dt);
            auto cmd = dev.begin_commands();
            REQUIRE(ed->render(cmd).ok());
            REQUIRE(ui->prepare(cmd).ok());
            cmd.submit_and_wait();
        }
    }
    ~Studio() {
        ed.reset();
        ui.reset();
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
};

} // namespace

TEST_CASE("studio tokens: text and accents meet WCAG contrast on every surface") {
    const ImVec4 surfaces[] = {tk::kSurfaceBase, tk::kSurfacePanel, tk::kSurfaceRaised, tk::kSurfaceHover};
    for (const ImVec4& s : surfaces) {
        CHECK(ui::contrast_ratio(tk::kText, s) >= 7.0f);         // AAA body text
        CHECK(ui::contrast_ratio(tk::kTextMuted, s) >= 4.5f);    // AA secondary text
        CHECK(ui::contrast_ratio(tk::kTextDisabled, s) >= 2.0f); // disabled text is exempt, but visible
        for (const ImVec4 tone : {tk::kAccent, tk::kSuccess, tk::kWarning, tk::kDanger, tk::kInfo})
            CHECK(ui::contrast_ratio(tone, s) >= 4.5f); // status text and icons
    }
    // Text on the accent fill (primary buttons) uses the base surface colour.
    CHECK(ui::contrast_ratio(tk::kSurfaceBase, tk::kAccent) >= 4.5f);
    CHECK(ui::contrast_ratio(ImVec4(1, 1, 1, 1), ImVec4(0, 0, 0, 1)) == doctest::Approx(21.0f));
    CHECK(ui::tone(ui::Tone::Danger).x == tk::kDanger.x);
}

TEST_CASE("studio tokens: visual language v3 keeps hints, field outlines and amber readable (ADR-1141)") {
    // Hints and placeholders sit on base, panel and field surfaces.
    for (const ImVec4& s : {tk::kSurfaceBase, tk::kSurfacePanel, tk::kSurfaceRaised})
        CHECK(ui::contrast_ratio(tk::kTextHint, s) >= 4.5f);
    // Field outlines are non-text marks: 3:1 against the panel they sit on.
    CHECK(ui::contrast_ratio(tk::kBorderField, tk::kSurfacePanel) >= 3.0f);
    // Text on amber fills and on selected rows.
    CHECK(ui::contrast_ratio(tk::kTextOnAccent, tk::kAccent) >= 7.0f);
    CHECK(ui::contrast_ratio(tk::kTextOnAccent, tk::kAccentHover) >= 7.0f);
    CHECK(ui::contrast_ratio(tk::kTextOnAccent, tk::kAccentPressed) >= 4.5f);
    for (const ImVec4& s : {tk::kSelection, tk::kSelectionInactive}) {
        CHECK(ui::contrast_ratio(tk::kText, s) >= 7.0f);
        CHECK(ui::contrast_ratio(tk::kTextMuted, s) >= 4.5f);
    }
    // Surfaces step up in luminance, so wells, panels and fields separate.
    const ImVec4 order[] = {tk::kSurfaceBase, tk::kSurfaceSunken, tk::kSurfacePanel, tk::kSurfaceRaised, tk::kSurfaceHover, tk::kSurfaceActive};
    for (std::size_t i = 1; i < std::size(order); ++i) CHECK(ui::relative_luminance(order[i]) > ui::relative_luminance(order[i - 1]));
    // The accent is the brand amber #F7A33A (docs/BRAND.md).
    CHECK(int(std::lround(tk::kAccent.x * 255)) == 0xF7);
    CHECK(int(std::lround(tk::kAccent.y * 255)) == 0xA3);
    CHECK(int(std::lround(tk::kAccent.z * 255)) == 0x3A);

    ImGuiStyle st{};
    ui::apply_gamut_theme(st);
    const ImVec4* c = st.Colors;
    // Amber keeps one meaning: value marks are neutral, focus and selection markers are amber.
    CHECK(ui::contrast_ratio(c[ImGuiCol_CheckMark], c[ImGuiCol_FrameBg]) >= 4.5f);
    CHECK(ui::contrast_ratio(c[ImGuiCol_SliderGrab], c[ImGuiCol_FrameBg]) >= 3.0f);
    CHECK(c[ImGuiCol_CheckMark].x != tk::kAccent.x);
    CHECK(c[ImGuiCol_NavCursor].x == tk::kAccent.x);
    CHECK(c[ImGuiCol_TabSelectedOverline].x == tk::kAccent.x);
    // Caption text (ImGui's TextDisabled) is the readable hint tone, on windows and fields.
    for (const ImGuiCol bg : {ImGuiCol_WindowBg, ImGuiCol_MenuBarBg, ImGuiCol_FrameBg})
        CHECK(ui::contrast_ratio(c[ImGuiCol_TextDisabled], c[bg]) >= 4.5f);
    CHECK(ui::contrast_ratio(c[ImGuiCol_Text], c[ImGuiCol_HeaderActive]) >= 7.0f);
}

TEST_CASE("studio: the high contrast theme keeps every text pair at 7:1 (ADR-1066)") {
    ImGuiStyle st{};
    ui::apply_gamut_theme(st);
    const ImGuiStyle dark = st;
    editor::Editor::apply_theme_colors(st, editor::Editor::Theme::Dark);
    CHECK(std::memcmp(st.Colors, dark.Colors, sizeof(st.Colors)) == 0); // Dark is the base theme
    editor::Editor::apply_theme_colors(st, editor::Editor::Theme::HighContrast);
    const ImVec4* c = st.Colors;
    const ImVec4 window = c[ImGuiCol_WindowBg];
    // Every fill text is drawn on, as an opaque colour.
    for (const ImGuiCol fill : {ImGuiCol_WindowBg, ImGuiCol_PopupBg, ImGuiCol_MenuBarBg, ImGuiCol_TitleBg, ImGuiCol_TitleBgActive,
                                ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_Button,
                                ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive, ImGuiCol_Header, ImGuiCol_HeaderHovered,
                                ImGuiCol_HeaderActive, ImGuiCol_Tab, ImGuiCol_TabHovered, ImGuiCol_TabSelected,
                                ImGuiCol_TableHeaderBg, ImGuiCol_TextSelectedBg}) {
        const std::string fill_name = ImGui::GetStyleColorName(fill);
        CAPTURE(fill_name);
        CHECK(c[fill].w == 1.0f);
        CHECK(ui::contrast_ratio(c[ImGuiCol_Text], c[fill]) >= 7.0f);        // AAA text
        CHECK(ui::contrast_ratio(c[ImGuiCol_TextDisabled], c[fill]) >= 4.5f); // disabled text still readable
    }
    // Outlines, focus and value marks are at least 3:1 (WCAG non-text contrast) against panels and fields.
    for (const ImGuiCol mark : {ImGuiCol_Border, ImGuiCol_Separator, ImGuiCol_CheckMark, ImGuiCol_SliderGrab, ImGuiCol_NavCursor,
                                ImGuiCol_TabSelectedOverline, ImGuiCol_ScrollbarGrab, ImGuiCol_TextLink, ImGuiCol_InputTextCursor})
        for (const ImVec4 bg : {window, c[ImGuiCol_FrameBg]}) {
            const std::string mark_name = ImGui::GetStyleColorName(mark);
            CAPTURE(mark_name);
            CHECK(ui::contrast_ratio(c[mark], bg) >= 3.0f);
        }
    CHECK(ui::contrast_ratio(c[ImGuiCol_Text], window) == doctest::Approx(21.0f)); // white on black
    CHECK(st.FrameBorderSize >= 1.0f); // fields and buttons are outlined, not only shaded
    CHECK(dark.FrameBorderSize == 0.0f);
}

TEST_CASE("studio: View > Theme switches the live style and is remembered (ADR-1066, ADR-1206)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    sfs::path prefs_dir;
    {
        Studio h;
        REQUIRE(h.init());
        prefs_dir = h.dir;
        CHECK(h.ed->theme() == editor::Editor::Theme::Dark);
        h.frames(1);
        ImGui::SetCurrentContext(h.ui->imgui());
        CHECK(ImGui::GetStyle().Colors[ImGuiCol_WindowBg].x == doctest::Approx(tk::kSurfacePanel.x));
        h.ed->set_theme(editor::Editor::Theme::HighContrast);
        h.frames(2);
        ImGui::SetCurrentContext(h.ui->imgui());
        CHECK(ImGui::GetStyle().Colors[ImGuiCol_WindowBg].x == 0.0f);
        CHECK(ImGui::GetStyle().Colors[ImGuiCol_Text].x == 1.0f);
        CHECK(ImGui::GetStyle().FrameBorderSize >= 1.0f);
        // Changing the interface size keeps the theme (both rebuild the style from the base).
        h.ed->set_ui_scale(1.25f);
        h.frames(2);
        ImGui::SetCurrentContext(h.ui->imgui());
        CHECK(ImGui::GetStyle().Colors[ImGuiCol_WindowBg].x == 0.0f);
        CHECK(ImGui::GetStyle().FontScaleMain == doctest::Approx(1.25f));
        auto text = fs::read_text(h.dir / "studio_preferences.json", 1u << 20);
        REQUIRE(text.ok());
        CHECK(text->find("\"high_contrast\"") != std::string::npos);
        // Code text size (ADR-1206): clamped, saved, and applied by the monospace font.
        h.ed->set_code_font_scale(5.0f);
        CHECK(h.ed->code_font_scale() == doctest::Approx(1.6f));
        h.ed->set_code_font_scale(1.2f);
        h.frames(1);
        CHECK(fs::read_text(h.dir / "studio_preferences.json", 1u << 20)->find("\"code_font_scale\"") != std::string::npos);
        // Copy the preferences out before this Studio's folder is removed.
        sfs::create_directories(prefs_dir.string() + "_keep");
        sfs::copy_file(h.dir / "studio_preferences.json", prefs_dir.string() + "_keep/studio_preferences.json");
    }
    const sfs::path keep = prefs_dir.string() + "_keep";
    {
        Studio h;
        REQUIRE(h.init({}, false, [&](editor::EditorOptions& o) { o.preferences_file = keep / "studio_preferences.json"; }));
        CHECK(h.ed->theme() == editor::Editor::Theme::HighContrast);
        CHECK(h.ed->code_font_scale() == doctest::Approx(1.2f));
        h.frames(1);
        ImGui::SetCurrentContext(h.ui->imgui());
        CHECK(ImGui::GetStyle().Colors[ImGuiCol_WindowBg].x == 0.0f);
        h.ed->set_theme(editor::Editor::Theme::Dark);
        h.frames(1);
        ImGui::SetCurrentContext(h.ui->imgui());
        CHECK(ImGui::GetStyle().Colors[ImGuiCol_WindowBg].x == doctest::Approx(tk::kSurfacePanel.x));
        CHECK(ImGui::GetStyle().FrameBorderSize == 0.0f);
    }
    std::error_code ec;
    sfs::remove_all(keep, ec);
}

TEST_CASE("studio: Inter typography, toolbar and status bar, console counts") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    ImFont* body = ImGui::GetIO().FontDefault;
    REQUIRE(body != nullptr);
    CHECK(std::strcmp(body->GetDebugName(), "Inter Medium") == 0);
    bool bold = false;
    for (ImFont* f : ImGui::GetIO().Fonts->Fonts)
        bold = bold || std::strcmp(f->GetDebugName(), "Inter Bold") == 0;
    CHECK(bold);
    // Theme comes from the tokens.
    CHECK(ImGui::GetStyle().Colors[ImGuiCol_WindowBg].x == doctest::Approx(tk::kSurfacePanel.x));
    CHECK(ImGui::GetStyle().Colors[ImGuiCol_CheckMark].x == doctest::Approx(tk::kText.x)); // neutral value mark (ADR-1141)
    CHECK(ImGui::GetStyle().Colors[ImGuiCol_NavCursor].x == doctest::Approx(tk::kAccent.x));

    REQUIRE(h.ed->create_project(h.dir / "Ux", "Ux", "3d").ok());
    h.frames(3);
    ImGui::SetCurrentContext(h.ui->imgui());
    ImGuiWindow* toolbar = ImGui::FindWindowByName("##toolbar");
    ImGuiWindow* status = ImGui::FindWindowByName("##statusbar");
    REQUIRE(toolbar != nullptr);
    REQUIRE(status != nullptr);
    CHECK(toolbar->Active);
    CHECK(status->Active);
    CHECK(toolbar->Size.y > ImGui::GetFrameHeight()); // room for padded icon buttons
    CHECK(status->Pos.y + status->Size.y == doctest::Approx(static_cast<float>(Studio::H)));

    // Console counts follow the log and the Clear action.
    h.ed->clear_console();
    CHECK(h.ed->console_counts().errors == 0);
    GAMUT_LOG_WARN("ux_test", "a warning");
    GAMUT_LOG_ERROR("ux_test", "an error");
    GAMUT_LOG_ERROR("ux_test", "another error");
    auto c = h.ed->console_counts();
    CHECK(c.errors == 2);
    CHECK(c.warnings == 1);
    h.ed->clear_console();
    c = h.ed->console_counts();
    CHECK(c.errors == 0);
    CHECK(c.warnings == 0);

    // The status bar's counters bring the Console to the front.
    h.ed->focus_console();
    h.frames(2);
    ImGui::SetCurrentContext(h.ui->imgui());
    ImGuiContext& g = *ImGui::GetCurrentContext();
    REQUIRE(g.NavWindow != nullptr);
    CHECK(std::strcmp(g.NavWindow->Name, "Console") == 0);
}

TEST_CASE("studio texture preview: View > Texture Preview samples the shipped textures and is saved (ADR-0501)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path proj = h.dir / "Preview";
    REQUIRE(h.ed->create_project(proj, "Preview", "3d").ok());
    h.frames(3);
    CHECK(h.ed->texture_preview() == "off");
    CHECK(h.ed->shipped_textures() == nullptr);
    CHECK_FALSE(h.ed->set_texture_preview("phone").ok());
    REQUIRE(h.ed->set_texture_preview("desktop").ok());
    REQUIRE(h.ed->shipped_textures() != nullptr);
    CHECK(h.ed->shipped_textures()->target() == "desktop");
    h.frames(3); // the viewport reloads its textures through the preview
    CHECK(h.ed->shipped_textures()->stats().assets > 0);
    REQUIRE(h.ed->open_project(proj).ok()); // saved in the project
    CHECK(h.ed->texture_preview() == "desktop");
    REQUIRE(h.ed->shipped_textures() != nullptr);
    REQUIRE(h.ed->set_texture_preview("off").ok());
    CHECK(h.ed->shipped_textures() == nullptr);
}

TEST_CASE("studio redraw: the main loop sleeps when nothing changes (ADR-0503)") {
    using editor::RedrawInput;
    using editor::RedrawMode;
    editor::RedrawMode m{};
    CHECK(editor::parse_redraw_mode("always", m));
    CHECK(m == RedrawMode::Always);
    CHECK(editor::parse_redraw_mode("when_needed", m));
    CHECK(m == RedrawMode::WhenNeeded);
    CHECK_FALSE(editor::parse_redraw_mode("sometimes", m));
    CHECK_FALSE(editor::parse_redraw_mode(nullptr, m));
    CHECK(std::strcmp(editor::redraw_mode_name(RedrawMode::Always), "always") == 0);

    RedrawInput in;
    in.since_input = 0.2; // just typed: keep drawing so tooltips and menus settle
    CHECK(editor::redraw_wait_seconds(in) == 0.0);
    in.since_input = 5.0; // idle: wake twice a second, minus the time already spent
    in.since_frame = 0.1;
    CHECK(editor::redraw_wait_seconds(in) == doctest::Approx(0.4));
    in.since_frame = 2.0;
    CHECK(editor::redraw_wait_seconds(in) == 0.0);
    in.since_frame = 0.0;
    in.continuous = true; // a preview or an import runs: full rate when focused
    CHECK(editor::redraw_wait_seconds(in) == 0.0);
    in.focused = false; // in the background: 10 fps
    CHECK(editor::redraw_wait_seconds(in) == doctest::Approx(0.1));
    in.continuous = false;
    CHECK(editor::redraw_wait_seconds(in) == doctest::Approx(0.5));
    in.minimized = true;
    CHECK(editor::redraw_wait_seconds(in) == doctest::Approx(0.5));
    in.realtime = true; // Play keeps its frame rate for connected players, even minimised
    CHECK(editor::redraw_wait_seconds(in) == 0.0);
    in = {};
    in.mode = RedrawMode::Always;
    in.focused = false;
    in.since_input = 100;
    CHECK(editor::redraw_wait_seconds(in) == 0.0);
    in = {}; // garbage timings never produce a negative or endless wait
    in.since_input = std::nan("");
    in.since_frame = -3;
    in.idle_wake_hz = 0;
    in.background_fps = -1;
    CHECK(editor::redraw_wait_seconds(in) == doctest::Approx(0.5));
}

TEST_CASE("studio redraw: continuous work is detected and the mode is saved (ADR-0503)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    CHECK(h.ed->redraw_mode() == editor::RedrawMode::WhenNeeded);
    REQUIRE(h.ed->create_project(h.dir / "Redraw", "Redraw", "3d").ok());
    for (int i = 0; i < 200 && h.ed->wants_continuous_frames(); ++i) h.frames(1);
    CAPTURE(std::string(h.ed->continuous_frame_reason() ? h.ed->continuous_frame_reason() : "-"));
    CHECK_FALSE(h.ed->wants_continuous_frames()); // an idle scene lets the loop sleep
    h.ed->play();
    CHECK(h.ed->play_state() != editor::PlayState::Editing);
    CHECK(h.ed->wants_continuous_frames());
    h.ed->stop();
    h.frames(2);
    CHECK_FALSE(h.ed->wants_continuous_frames());
    h.ed->set_redraw_mode(editor::RedrawMode::Always);
    {
        auto text = fs::read_text(h.ed->preferences_file());
        REQUIRE(text);
        auto doc = json::parse(text.value());
        REQUIRE(doc);
        CHECK(doc.value()["redraw"].as_string_or("") == "always");
    }
    h.ed->set_redraw_mode(editor::RedrawMode::WhenNeeded);
}

TEST_CASE("studio scripts: New Script, Open in Code Editor and error jumps (ADR-0504)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path proj = h.dir / "Code";
    REQUIRE(h.ed->create_project(proj, "Code", "3d").ok());
    h.frames(2);
    std::vector<std::vector<std::string>> launched;
    std::vector<sfs::path> paths;
    h.ed->set_code_editor_launcher([&](const std::vector<std::string>& argv, const fs::Path& p) {
        launched.push_back(argv);
        paths.push_back(p);
        return Status{};
    });

    // New Script writes a behaviour named after the file, numbered when the name is taken.
    auto a = h.ed->create_script();
    REQUIRE(a);
    auto b = h.ed->create_script("scripts/");
    REQUIRE(b);
    REQUIRE(h.ed->assets()->find(*a) != nullptr);
    CHECK(h.ed->assets()->find(*a)->path == "scripts/NewBehaviour.luau");
    CHECK(h.ed->assets()->find(*b)->path == "scripts/NewBehaviour2.luau");
    auto text = fs::read_text(proj / "assets/scripts/NewBehaviour2.luau");
    REQUIRE(text);
    CHECK(text->find("local NewBehaviour2 = {}") != std::string::npos);
    CHECK_FALSE(h.ed->create_script("scripts/NewBehaviour.luau").ok()); // never overwrites
    CHECK_FALSE(h.ed->create_script("../outside.luau").ok());

    // Attaching in the same step, undoable.
    const scene::Entity e = h.ed->create_entity(editor::Primitive::Cube);
    auto door = h.ed->create_script("gameplay/door", e);
    REQUIRE(door);
    const auto* sc = h.ed->active_scene().world().get<script::ScriptComponent>(e);
    REQUIRE(sc);
    CHECK(sc->script == "gameplay/door.luau");
    CHECK(fs::read_text(proj / "assets/gameplay/door.luau")->find("local Door = {}") != std::string::npos);
    h.ed->undo();
    CHECK_FALSE(h.ed->active_scene().world().has<script::ScriptComponent>(e));

    // Open in Code Editor resolves assets/ and project paths and fills in the line.
    h.ed->set_code_editor_command("myeditor --line {line} {file}");
    REQUIRE(h.ed->open_in_code_editor("gameplay/door.luau", 7).ok());
    REQUIRE(launched.size() == 1);
    CHECK(launched[0].size() == 4);
    CHECK(launched[0][0] == "myeditor");
    CHECK(launched[0][2] == "7");
    CHECK(sfs::equivalent(launched[0][3], proj / "assets/gameplay/door.luau"));
    CHECK_FALSE(h.ed->open_in_code_editor("nope.luau").ok());
    CHECK_FALSE(h.ed->open_in_code_editor("../../etc/passwd").ok());
    CHECK(h.ed->resolve_project_file("gamut.project") == (proj / "gamut.project").lexically_normal());

    // A Console line or a compile error opens at its line (in the external editor when the
    // Script Editor preference is off; ADR-0978 covers the in-Studio route).
    h.ed->set_studio_script_editor(false);
    CHECK(h.ed->open_source_location("[script] gameplay/door.luau:12: attempt to call a nil value"));
    REQUIRE(launched.size() == 2);
    CHECK(launched[1][2] == "12");
    CHECK_FALSE(h.ed->open_source_location("nothing to open here"));
    player::Diagnostic d;
    d.category = player::Category::Script;
    d.path = "gameplay/door.luau";
    d.message = "gameplay/door.luau:3: Expected identifier";
    CHECK(h.ed->go_to_problem(d));
    REQUIRE(launched.size() == 3);
    CHECK(launched[2][2] == "3");

    // Show in Folder opens the containing folder; the command is saved with the preferences.
    REQUIRE(h.ed->show_in_file_manager("gameplay/door.luau").ok());
    REQUIRE(paths.size() == 4);
    CHECK(launched[3].empty());
    CHECK(sfs::equivalent(paths[3], proj / "assets/gameplay"));
    auto prefs = fs::read_text(h.ed->preferences_file());
    REQUIRE(prefs);
    auto doc = json::parse(prefs.value());
    REQUIRE(doc);
    CHECK(doc.value()["code_editor"].as_string_or("") == "myeditor --line {line} {file}");
    h.ed->set_code_editor_command("");
}

TEST_CASE("studio launcher: an unpacked release finds its samples beside bin/") {
    const sfs::path root = sfs::temp_directory_path() / "gamut_samples_lookup";
    std::error_code ec;
    sfs::remove_all(root, ec);
    sfs::create_directories(root / "bin");
    sfs::create_directories(root / "src_samples");
    // Nothing beside the executable: the source tree the build came from is used.
    CHECK(editor::find_samples_dir(root / "bin", "", root / "src_samples") == root / "src_samples");
    CHECK(editor::find_samples_dir(root / "bin", "", {}).empty());
    // Release layout: <root>/bin/gamut_editor and <root>/samples.
    sfs::create_directories(root / "samples");
    CHECK(editor::find_samples_dir(root / "bin", "", root / "src_samples") == root / "samples");
    // GAMUT_SAMPLES_DIR wins, and a missing folder there gives no samples rather than a guess.
    CHECK(editor::find_samples_dir(root / "bin", (root / "src_samples").string(), {}) == root / "src_samples");
    CHECK(editor::find_samples_dir(root / "bin", (root / "missing").string(), {}).empty());
    sfs::remove_all(root, ec);
}

TEST_CASE("studio launcher: new-project validation explains every problem in plain words") {
    const sfs::path root = sfs::temp_directory_path() / ("gamut_np_" + Uuid::generate().to_string().substr(0, 8));
    sfs::create_directories(root / "Busy");
    { std::ofstream(root / "Busy" / "notes.txt") << "x"; }
    sfs::create_directories(root / "Empty");
    { std::ofstream(root / "Taken.txt") << "x"; }
    using editor::Editor;
    CHECK(Editor::new_project_problem(root, "").find("name") != std::string::npos);
    CHECK(Editor::new_project_problem(root, "   ").find("name") != std::string::npos);
    CHECK(Editor::new_project_problem(root, " Lead").find("space") != std::string::npos);
    CHECK(Editor::new_project_problem(root, "Dot.").find("dot") != std::string::npos);
    CHECK(Editor::new_project_problem(root, "a/b").find("'/'") != std::string::npos);
    CHECK(Editor::new_project_problem(root, "What?").find("'?'") != std::string::npos);
    CHECK(Editor::new_project_problem(root, "CON").find("reserved") != std::string::npos);
    CHECK(Editor::new_project_problem(root, "lpt1").find("reserved") != std::string::npos);
    CHECK(Editor::new_project_problem(root, std::string(101, 'a')).find("long") != std::string::npos);
    CHECK(Editor::new_project_problem({}, "Game").find("where") != std::string::npos);
    CHECK(Editor::new_project_problem(root / "Taken.txt", "Game").find("file") != std::string::npos);
    CHECK(Editor::new_project_problem(root, "Busy").find("not empty") != std::string::npos);
    CHECK(Editor::new_project_problem(root, "Taken.txt").find("file") != std::string::npos);
    CHECK(Editor::new_project_problem(root, "Empty").empty());
    CHECK(Editor::new_project_problem(root, "My Game").empty());
    CHECK(Editor::new_project_problem(root / "not-yet-created", "My Game").empty());
    REQUIRE(project::Project::create(root / "Existing", "Existing", "2d").ok());
    CHECK(Editor::new_project_problem(root, "Existing").find("already exists") != std::string::npos);
    std::error_code ec;
    sfs::remove_all(root, ec);
}

TEST_CASE("studio launcher: pages, samples list and opening a sample copy") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    const sfs::path samples =
        sfs::temp_directory_path() / ("gamut_samples_" + Uuid::generate().to_string().substr(0, 8));
    REQUIRE(project::Project::create(samples / "zeta_demo", "Zeta Demo", "2d").ok());
    REQUIRE(project::Project::create(samples / "alpha_demo", "Alpha Demo", "2d").ok());
    {
        std::ofstream(samples / "alpha_demo" / "README.md")
            << "# Alpha Demo\n\nA tiny test sample.\nIt has two lines.\n\n## Controls\nNone.\n";
    }
    sfs::create_directories(samples / "not_a_project");
    sfs::create_directories(samples / "alpha_demo" / ".gamut" / "cache");
    { std::ofstream(samples / "alpha_demo" / ".gamut" / "cache" / "stale.bin") << "x"; }

    Studio s;
    REQUIRE(s.init(samples));
    // No recent projects yet: the launcher starts on New Project.
    CHECK(s.ed->launcher_page() == editor::LauncherPage::New);
    const auto& list = s.ed->samples();
    REQUIRE(list.size() == 2); // the plain folder is skipped
    CHECK(list[0].name == "Alpha Demo");
    CHECK(list[1].name == "Zeta Demo");
    CHECK(list[0].summary == "A tiny test sample. It has two lines.");

    for (const auto page : {editor::LauncherPage::New, editor::LauncherPage::Recent, editor::LauncherPage::Samples,
                            editor::LauncherPage::Learn}) {
        s.ed->set_launcher_page(page);
        CHECK(s.ed->launcher_page() == page);
        s.frames(2);
        CHECK_FALSE(s.ed->has_project());
    }

    const sfs::path projects = s.dir / "Projects";
    REQUIRE(s.ed->open_sample_copy(list[0].dir, projects).ok());
    REQUIRE(s.ed->has_project());
    CHECK(s.ed->project()->root().string() == (projects / "alpha_demo").string());
    CHECK(sfs::exists(projects / "alpha_demo" / "README.md"));
    CHECK_FALSE(sfs::exists(projects / "alpha_demo" / ".gamut" / "cache" / "stale.bin")); // caches are not copied
    s.frames(2);
    s.ed->close_project();
    // A second copy never overwrites the first one.
    REQUIRE(s.ed->open_sample_copy(list[0].dir, projects).ok());
    CHECK(s.ed->project()->root().string() == (projects / "alpha_demo 2").string());
    s.ed->close_project();
    CHECK_FALSE(s.ed->open_sample_copy(samples / "not_a_project", projects).ok());
    // The original sample is untouched.
    CHECK(project::Project::is_project_dir(samples / "alpha_demo"));
    CHECK(sfs::exists(samples / "alpha_demo" / ".gamut" / "cache" / "stale.bin"));

    // With recent projects the launcher opens on Recent (unless a page was picked).
    editor::EditorOptions o;
    o.recent_file = s.dir / "recent.json";
    o.default_project_dir = s.dir;
    auto e2 = editor::Editor::create(*gpu().ctx, *s.ui, nullptr, nullptr, o);
    REQUIRE(e2);
    CHECK(e2.value()->launcher_page() == editor::LauncherPage::Recent);
    CHECK(e2.value()->samples().empty()); // no samples folder configured
    e2.value().reset();
    std::error_code ec;
    sfs::remove_all(samples, ec);
}

TEST_CASE("studio workspace: every panel reopens from the Window menu, layout presets dock them") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Proj", "Proj", "3d").ok());
    ImGui::SetCurrentContext(h.ui->imgui());
    h.frames(3);
    const auto docked = [](const char* name) {
        ImGuiWindow* w = ImGui::FindWindowByName(name);
        return w && w->DockNode != nullptr && w->Active;
    };
    for (const char* name : {"Viewport", "Hierarchy", "Inspector", "Assets", "Console"})
        CHECK(docked(name));

    // The viewport cannot be closed; core panels close and come back.
    h.ed->set_panel_open(editor::Panel::Viewport, false);
    CHECK(h.ed->panel_open(editor::Panel::Viewport));
    h.ed->set_panel_open(editor::Panel::Hierarchy, false);
    h.ed->set_panel_open(editor::Panel::Console, false);
    h.frames(2);
    CHECK_FALSE(h.ed->panel_open(editor::Panel::Hierarchy));
    CHECK_FALSE(ImGui::FindWindowByName("Hierarchy")->Active);
    h.ed->show_panel(editor::Panel::Hierarchy);
    h.ed->focus_console(); // the status bar's error count reopens a closed Console too
    h.frames(3);
    CHECK(docked("Hierarchy"));
    CHECK(h.ed->panel_open(editor::Panel::Console));
    CHECK(docked("Console"));

    // show_panel brings a docked tab to the front.
    h.ed->show_panel(editor::Panel::Assets);
    h.frames(3);
    ImGuiWindow* assets = ImGui::FindWindowByName("Assets");
    REQUIRE(assets);
    REQUIRE(assets->DockNode);
    CHECK(assets->DockNode->SelectedTabId == assets->TabId);

    // Every panel has a title and a palette command; every layout docks its tools.
    for (int i = 0; i < static_cast<int>(editor::Panel::Count); ++i)
        CHECK(std::strlen(editor::panel_title(static_cast<editor::Panel>(i))) > 0);
    std::size_t window_cmds = 0;
    for (const auto& c : h.ed->commands())
        if (c.name.starts_with("Window: ")) ++window_cmds;
    CHECK(window_cmds ==
          static_cast<std::size_t>(editor::Panel::Count) + static_cast<std::size_t>(editor::Layout::Count) + 1);

    h.ed->apply_layout(editor::Layout::Animation);
    h.frames(4);
    CHECK(h.ed->layout() == editor::Layout::Animation);
    CHECK(h.ed->panel_open(editor::Panel::Animation));
    CHECK(h.ed->panel_open(editor::Panel::Sequencer));
    CHECK(docked("Animation"));
    CHECK(docked("Sequencer"));
    // The workspace's tool is the visible tab of its dock, not Assets (workspace focus).
    ImGuiWindow* anim = ImGui::FindWindowByName("Animation");
    REQUIRE(anim);
    REQUIRE(anim->DockNode);
    CHECK(anim->DockNode->SelectedTabId == anim->TabId);

    h.ed->apply_layout(editor::Layout::Scripting);
    h.frames(4);
    CHECK_FALSE(h.ed->panel_open(editor::Panel::Animation)); // presets close tools they do not use
    CHECK(h.ed->panel_open(editor::Panel::GraphEditor));
    ImGuiWindow* graph = ImGui::FindWindowByName("###GraphEditor");
    REQUIRE(graph);
    REQUIRE(graph->DockNode);
    CHECK(graph->DockNode->SelectedTabId == graph->TabId); // in front of the Viewport
    CHECK(graph->DockNode == ImGui::FindWindowByName("Viewport")->DockNode);

    h.ed->apply_layout(editor::Layout::Debugging);
    h.frames(4);
    CHECK(h.ed->show_profiler());
    CHECK(docked("Profiler"));
    CHECK(docked("Network"));

    // Reset Layout puts an undocked panel back.
    ImGui::DockContextQueueUndockWindow(ImGui::GetCurrentContext(), ImGui::FindWindowByName("Inspector"));
    h.frames(2);
    CHECK(ImGui::FindWindowByName("Inspector")->DockNode == nullptr);
    h.ed->apply_layout(h.ed->layout());
    h.frames(3);
    CHECK(docked("Inspector"));
    for (int i = 0; i < static_cast<int>(editor::Layout::Count); ++i) {
        h.ed->apply_layout(static_cast<editor::Layout>(i));
        h.frames(2);
        for (const char* name : {"Viewport", "Hierarchy", "Inspector", "Assets", "Console"})
            CHECK(docked(name));
    }
    h.ed->apply_layout(editor::Layout::Default);
    h.frames(2);
}

TEST_CASE("studio problems: project checks run in the background and jump to the problem") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    CHECK_FALSE(h.ed->problems().has_value());
    h.ed->check_project(); // no project: nothing happens
    CHECK_FALSE(h.ed->checking_project());

    REQUIRE(h.ed->create_project(h.dir / "Proj", "Proj", "3d").ok());
    // Opening a project starts a check by itself.
    h.ed->wait_for_project_check();
    REQUIRE(h.ed->problems().has_value());
    CHECK(h.ed->problems()->diagnostics.empty());
    CHECK(h.ed->problems()->scenes >= 1);
    CHECK(h.ed->problems_error().empty());
    h.ed->show_panel(editor::Panel::Problems);
    h.frames(3);
    ImGuiWindow* panel = ImGui::FindWindowByName("###Problems");
    REQUIRE(panel);
    CHECK(panel->DockNode != nullptr);
    CHECK(panel->DockNode == ImGui::FindWindowByName("Console")->DockNode); // tabbed with the Console
    CHECK(panel->DockNode->SelectedTabId == panel->TabId);

    // Break a script used by scene entities and save: the save re-checks.
    const sfs::path script = h.dir / "Proj" / "assets" / "scripts" / "crate.luau";
    REQUIRE(sfs::exists(script));
    { std::ofstream(script, std::ios::app) << "\nlocal x = = 1\n"; }
    REQUIRE(h.ed->save_scene().ok());
    CHECK(h.ed->checking_project());
    h.frames(1); // drawing while the check runs is fine
    h.ed->wait_for_project_check();
    REQUIRE(h.ed->problems().has_value());
    const auto& report = *h.ed->problems();
    CHECK(report.errors() >= 2);
    const player::Diagnostic* entity_problem = nullptr;
    for (const auto& d : report.diagnostics)
        if (d.path == h.ed->scene_path() && !d.entity_name.empty()) entity_problem = &d;
    REQUIRE(entity_problem);
    const std::string entity_name = entity_problem->entity_name;
    h.frames(3); // the list renders with problems in it
    CHECK(std::string(panel->Name).starts_with("Problems ("));

    // Going to an entity problem selects that entity.
    h.ed->clear_selection();
    REQUIRE(h.ed->go_to_problem(*entity_problem));
    const scene::Entity picked = h.ed->selected();
    REQUIRE_FALSE(picked.is_null());
    CHECK(h.ed->edit_scene().world().get<scene::Name>(picked)->value == entity_name);

    // Two quick requests while one runs collapse into one more check, not a pile of threads.
    h.ed->check_project();
    h.ed->check_project();
    h.ed->check_project();
    h.ed->wait_for_project_check();
    CHECK_FALSE(h.ed->checking_project());

    // Fixing the script and checking again clears the list.
    {
        std::string text = *fs::read_text(script);
        text.erase(text.find("\nlocal x = = 1\n"));
        std::ofstream(script, std::ios::trunc) << text;
    }
    h.ed->check_project();
    h.ed->wait_for_project_check();
    CHECK(h.ed->problems()->diagnostics.empty());
    h.frames(2);

    // Closing the project waits for a running check and forgets the result.
    h.ed->check_project();
    h.ed->close_project();
    CHECK_FALSE(h.ed->checking_project());
    CHECK_FALSE(h.ed->problems().has_value());
}

TEST_CASE("studio export: Export Game builds a runnable folder off the UI thread") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    CHECK_FALSE(h.ed->start_export(h.dir / "out", "Game").ok()); // no project
    REQUIRE(h.ed->create_project(h.dir / "Tiny Game", "Tiny Game", "2d").ok());
    // Next to the project: the exporter refuses folders inside it (ADR-0414).
    CHECK(h.ed->default_export_dir() == h.dir / "Tiny Game Export");
    if (h.ed->start_export(h.dir / "Tiny Game" / "build" / "Tiny", "Tiny").ok()) h.ed->wait_for_export();
    CHECK(h.ed->export_error().find("outside the project") != std::string::npos);

    // The dialog opens with defaults and renders while the project check runs.
    h.ed->open_export_dialog();
    h.frames(2);
    CHECK(ImGui::FindWindowByName("Export Game") != nullptr);
    h.ed->wait_for_project_check();
    h.frames(2);

    // Wrong folders are refused before any work starts.
    { std::ofstream(h.dir / "a_file") << "x"; }
    CHECK_FALSE(h.ed->start_export(h.dir / "a_file", "Game").ok());
    sfs::create_directories(h.dir / "busy");
    { std::ofstream(h.dir / "busy" / "notes.txt") << "x"; }
    const Status busy = h.ed->start_export(h.dir / "busy", "Game");
    REQUIRE_FALSE(busy.ok());
    CHECK(busy.error().message.find("other files") != std::string::npos);
    CHECK_FALSE(h.ed->start_export({}, "Game").ok());
    CHECK_FALSE(h.ed->exporting());

    const sfs::path out = h.dir / "export";
    REQUIRE(h.ed->start_export(out, "Tiny").ok());
    CHECK(h.ed->exporting());
    CHECK_FALSE(h.ed->start_export(out, "Tiny").ok()); // one at a time
    h.frames(1);                                       // the editor keeps drawing meanwhile
    h.ed->wait_for_export();
    CHECK_FALSE(h.ed->exporting());
    REQUIRE_MESSAGE(h.ed->last_export().has_value(), h.ed->export_error());
    const auto& r = *h.ed->last_export();
    CHECK(r.files > 0);
    // macOS exports an .app bundle (ADR-0437): the pack and manifest live in Contents/Resources.
    const sfs::path res = r.bundle.empty() ? out : r.bundle / "Contents" / "Resources";
    CHECK(sfs::exists(res / "game" / "game.vpak"));
    CHECK(sfs::exists(res / "export.json"));
    CHECK(sfs::exists(r.executable));
    CHECK(r.executable.filename().string().starts_with("Tiny"));
    h.frames(2); // the dialog shows the result

    // Exporting again into a previous export is allowed (it replaces it).
    REQUIRE(h.ed->start_export(out, "Tiny").ok());
    h.ed->wait_for_export();
    CHECK(h.ed->last_export().has_value());
    CHECK(h.ed->export_error().empty());
    h.ed->close_project();
    CHECK_FALSE(h.ed->last_export().has_value());
}

TEST_CASE("studio diagnostics: Report a Problem bundles crash reports, logs and Studio facts") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init({}, true));
    ImGui::SetCurrentContext(h.ui->imgui());
    // The previous session crashed: the notice shows on the start screen without blocking it.
    CHECK(h.ed->crash_notice_visible());
    h.frames(2);
    CHECK(ImGui::FindWindowByName("##crash_notice") != nullptr);
    h.ed->set_crash_notice(false);

    const sfs::path diag = h.dir / "diagnostics";
    CHECK(h.ed->diagnostics_dir() == diag);
    CHECK(h.ed->default_bundle_path().extension() == ".zip");
    CHECK(h.ed->default_bundle_path().filename().string().starts_with("gamut-diagnostics-"));
    sfs::create_directories(diag / "crashes");
    sfs::create_directories(diag / "logs");
    { std::ofstream(diag / "crashes" / "crash-1700000000-42-gamut_editor.txt") << "reason: SIGSEGV\n"; }
    {
        std::ofstream(diag / "logs" / "gamut_editor-1700000000-42.log")
            << "[info] opened " << (h.dir / "Bug Game").string() << "\n";
    }

    CHECK_FALSE(h.ed->start_diagnostics_bundle({}).ok());
    CHECK_FALSE(h.ed->start_diagnostics_bundle(h.dir / "bundle.txt").ok());
    CHECK_FALSE(h.ed->start_diagnostics_bundle(h.dir).ok()); // a folder

    REQUIRE(h.ed->create_project(h.dir / "Bug Game", "Bug Game", "2d").ok());
    h.ed->wait_for_project_check();
    h.ed->open_diagnostics_dialog();
    h.frames(2);
    CHECK(ImGui::FindWindowByName("Create Diagnostics Bundle") != nullptr);

    const sfs::path out = h.dir / "reports" / "bug.zip";
    REQUIRE(h.ed->start_diagnostics_bundle(out).ok());
    CHECK(h.ed->creating_bundle());
    CHECK_FALSE(h.ed->start_diagnostics_bundle(out).ok()); // one at a time
    h.frames(1);                                           // the editor keeps drawing meanwhile
    h.ed->wait_for_bundle();
    CHECK_FALSE(h.ed->creating_bundle());
    REQUIRE_MESSAGE(h.ed->last_bundle().has_value(), h.ed->bundle_error());
    const auto& r = *h.ed->last_bundle();
    CHECK(r.crash_reports == 1);
    CHECK(r.logs == 1);
    REQUIRE(sfs::exists(out));
    const auto bytes = fs::read_binary(out);
    REQUIRE(bytes.ok());
    const auto entries = zip::read(bytes.value());
    REQUIRE(entries.ok());
    std::string studio, gpu_txt, all;
    for (const auto& e : entries.value()) {
        const std::string text(e.data.begin(), e.data.end());
        all += text;
        if (e.name == "extra/studio.txt") studio = text;
        if (e.name == "extra/gpu.txt") gpu_txt = text;
    }
    CHECK(studio.find("project: Bug Game") != std::string::npos);
    CHECK(studio.find("open panels:") != std::string::npos);
    CHECK(gpu_txt.find("backend:") != std::string::npos);
    // Redacted by default: the project folder never appears, not even in the log.
    CHECK(all.find((h.dir / "Bug Game").string()) == std::string::npos);
    h.frames(2); // the dialog shows the result

    // About renders.
    h.ed->open_about_dialog();
    h.frames(2);
    CHECK(ImGui::FindWindowByName("About Gamut Studio") != nullptr);
}

TEST_CASE("studio hierarchy: deep trees start collapsed, search keeps parents, selection is revealed") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Tree Game", "Tree Game", "3d").ok());
    h.frames(2);
    const std::size_t total = h.ed->edit_scene().size();
    const std::size_t collapsed = h.ed->hierarchy_rows();
    CHECK(collapsed > 0);
    CHECK(collapsed < total / 2); // the characters' bones are not listed until opened

    // Search: matches plus the parents that lead to them, nothing else.
    h.ed->set_hierarchy_filter("hand.l");
    h.frames(2);
    CHECK(h.ed->hierarchy_matches() >= 2); // Hand.L and Socket.Hand.L on each character
    CHECK(h.ed->hierarchy_rows() > h.ed->hierarchy_matches());
    CHECK(h.ed->hierarchy_rows() < collapsed + 40);
    h.ed->set_hierarchy_filter("HAND.L"); // case does not matter
    h.frames(1);
    const std::size_t upper = h.ed->hierarchy_matches();
    CHECK(upper >= 2);
    h.ed->set_hierarchy_filter("no such entity");
    h.frames(2);
    CHECK(h.ed->hierarchy_matches() == 0);
    CHECK(h.ed->hierarchy_rows() == 0);
    h.ed->set_hierarchy_filter("");
    h.frames(2);
    CHECK(h.ed->hierarchy_rows() == collapsed);

    // Selecting a bone (as a viewport click does) opens its parents.
    const auto hand = h.ed->edit_scene().find_by_name("Hand.L");
    REQUIRE_FALSE(hand.is_null());
    h.ed->select(hand);
    h.frames(3);
    CHECK(h.ed->hierarchy_rows() > collapsed);

    // The create menu adds with the new entity selected, also as a child.
    const std::size_t before = h.ed->edit_scene().size();
    const auto cube = h.ed->create_entity(editor::Primitive::Cube, hand);
    REQUIRE_FALSE(cube.is_null());
    CHECK(h.ed->edit_scene().parent(cube) == hand);
    CHECK(h.ed->edit_scene().size() == before + 1);
    h.frames(2);
}

TEST_CASE("studio inspector: Add Component lists plain names by category and adds in one undo step") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Inspect Game", "Inspect Game", "3d").ok());
    h.frames(2);

    // Nothing selected: the Inspector explains what to do instead of showing a blank panel.
    h.ed->clear_selection();
    h.frames(2);

    const auto cube = h.ed->create_entity(editor::Primitive::Cube, {});
    REQUIRE_FALSE(cube.is_null());
    const auto find = [&](std::string_view id) -> std::optional<editor::ComponentChoice> {
        for (const auto& c : h.ed->component_choices(cube))
            if (c.id == id) return c;
        return std::nullopt;
    };
    const auto body = find("RigidBody");
    REQUIRE(body.has_value());
    CHECK(body->category == "Physics 3D");
    CHECK(body->name == "Rigid Body");
    CHECK_FALSE(body->description.empty());
    CHECK_FALSE(body->present);
    const auto body2d = find("RigidBody2D");
    REQUIRE(body2d.has_value());
    CHECK(body2d->name == "Rigid Body 2D");
    // No-code behaviours come straight after rendering, each explained in plain words.
    const auto platformer = find("PlatformerMovement");
    REQUIRE(platformer.has_value());
    CHECK(platformer->category == "Behaviours");
    CHECK(platformer->name == "Platformer Movement");
    std::string previous_category;
    std::vector<std::string> categories;
    for (const auto& c : h.ed->component_choices(cube)) {
        if (c.category != previous_category) categories.push_back(previous_category = c.category);
        if (c.category == "Behaviours") CHECK_MESSAGE(!c.description.empty(), c.id);
    }
    REQUIRE(categories.size() > 2);
    CHECK(categories[0] == "Rendering");
    CHECK(categories[1] == "Behaviours");
    for (const auto& c : h.ed->component_choices(cube)) {
        CHECK_FALSE(c.name.empty());
        CHECK_FALSE(c.category.empty());
    }

    CHECK(h.ed->add_component(cube, "RigidBody"));
    CHECK(find("RigidBody")->present);
    CHECK_FALSE(h.ed->add_component(cube, "RigidBody")); // already there
    CHECK_FALSE(h.ed->add_component(cube, "NoSuchComponent"));
    h.ed->undo();
    CHECK_FALSE(find("RigidBody")->present);

    // The picker opens and draws with the cube selected; readable labels everywhere.
    h.ed->select(cube);
    h.ed->open_add_component();
    h.frames(8);
}

TEST_CASE("studio inspector: particle colour gradients and size curves draw and save (ADR-0209)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Fx Game", "Fx Game", "3d").ok());
    h.frames(2);
    const auto fx = h.ed->create_entity(editor::Primitive::Empty, {});
    REQUIRE_FALSE(fx.is_null());
    REQUIRE(h.ed->add_component(fx, "ParticleEmitter"));
    h.ed->select(fx);
    h.frames(2);
    // Look the component up after adding it (adding components moves the entity in storage).
    auto* c = h.ed->edit_scene().world().get<particles::ParticleEmitterComponent>(fx);
    REQUIRE(c);
    c->color_over_life = {{0, {1, 1, 1, 1}}, {0.35f, {1, 0.5f, 0.1f, 1}}, {1, {0.2f, 0, 0, 0}}};
    c->size_over_life = {{0, 0.3f}, {0.2f, 1.5f}, {1, 1}};
    // The Inspector draws the gradient bar and the curve plot for the selected emitter.
    h.frames(4);
    // Serialized as [[time, r, g, b, a], ...] and [[time, value], ...]; loads back unchanged.
    const auto* schema = scene::find_schema("ParticleEmitter");
    REQUIRE(schema);
    const json::Value v = schema->save(c);
    const json::Value* grad = v.find("color_over_life");
    REQUIRE(grad);
    REQUIRE(grad->size() == 3);
    CHECK((*grad)[1].size() == 5);
    CHECK(std::abs((*grad)[1][0].as_float() - 0.35f) < 1e-6f);
    particles::ParticleEmitterComponent back;
    REQUIRE(schema->load(&back, v).ok());
    CHECK(back.color_over_life == c->color_over_life);
    CHECK(back.size_over_life.size() == 3);
}

TEST_CASE("studio console: severity toggles, search, merged repeats and copy text") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Console Game", "Console Game", "3d").ok());
    h.ed->focus_console();
    h.frames(2);
    h.ed->clear_console();
    h.frames(2);
    // Other systems may log at any time; every line here carries "zq" and the checks search for it.
    h.ed->set_console_filter("zq");

    GAMUT_LOG_INFO("zqgame", "coin collected");
    GAMUT_LOG_INFO("zqgame", "coin collected");
    GAMUT_LOG_INFO("zqgame", "coin collected");
    GAMUT_LOG_WARN("zqaudio", "sound missing: jump.wav");
    GAMUT_LOG_ERROR("zqgame", "player.luau:12: attempt to index nil");
    h.frames(2);
    CHECK(h.ed->console_rows() == 3); // the three repeats are one row
    const std::string all = h.ed->console_text();
    CHECK(all.find("coin collected (x3)") != std::string::npos);
    CHECK(all.find("sound missing") != std::string::npos);

    h.ed->set_console_collapse(false);
    CHECK(h.ed->console_rows() == 5);
    h.ed->set_console_collapse(true);

    h.ed->set_console_levels(false, false, true); // errors only
    h.frames(1);
    CHECK(h.ed->console_rows() == 1);
    CHECK(h.ed->console_text().find("attempt to index nil") != std::string::npos);
    h.ed->set_console_levels(true, true, true);

    h.ed->set_console_filter("ZQAUDIO"); // category, any case
    h.frames(1);
    CHECK(h.ed->console_rows() == 1);
    h.ed->set_console_filter("nothing like this");
    h.frames(2); // the "Nothing to show" state draws
    CHECK(h.ed->console_rows() == 0);
    h.ed->set_console_filter("zq");
    CHECK(h.ed->console_rows() == 3);
    h.ed->set_console_filter("");
    CHECK(h.ed->console_rows() >= 3);
    h.ed->clear_console();
    h.frames(1);
    h.ed->set_console_filter("zq");
    CHECK(h.ed->console_rows() == 0);
}

TEST_CASE("studio assets: search, type and folder filters, plain type names, empty states") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    CHECK(std::string(editor::Editor::asset_kind_label(assets::AssetKind::Texture)) == "Image");
    CHECK(std::string(editor::Editor::asset_kind_label(assets::AssetKind::Model)) == "3D Model");
    CHECK(std::string(editor::Editor::asset_kind_label(assets::AssetKind::SpriteSheet)) == "Sprite Sheet");

    REQUIRE(h.ed->create_project(h.dir / "Asset Game", "Asset Game", "3d").ok());
    h.frames(2);
    const std::size_t total = h.ed->asset_rows();
    REQUIRE(total > 0);
    const auto folders = h.ed->asset_folders();
    REQUIRE_FALSE(folders.empty());
    CHECK(std::is_sorted(folders.begin(), folders.end()));

    // A folder narrows the list (to it and below) and every folder holds something.
    std::size_t in_folders = 0;
    for (const auto& f : folders) {
        h.ed->set_asset_folder(f);
        const auto recs = h.ed->assets()->records();
        if (std::none_of(recs.begin(), recs.end(), [&](const auto& r) { return r.path.starts_with(f + "/"); })) continue; // empty on disk
        CHECK(h.ed->asset_rows() > 0);
        CHECK(h.ed->asset_rows() <= total);
        if (f.find('/') == std::string::npos) in_folders += h.ed->asset_rows();
    }
    h.ed->set_asset_folder("");
    CHECK(in_folders <= total);

    // Empty folders: create (shown in the list and selected), refuse bad names, delete when empty.
    REQUIRE(h.ed->create_asset_folder("levels/forest").ok());
    CHECK(h.ed->asset_folder() == "levels/forest");
    {
        const auto now = h.ed->asset_folders();
        CHECK(std::ranges::find(now, "levels/forest") != now.end());
        CHECK(std::ranges::find(now, "levels") != now.end());
    }
    CHECK_FALSE(h.ed->create_asset_folder("levels/forest").ok()); // exists
    CHECK_FALSE(h.ed->create_asset_folder("../escape").ok());
    CHECK_FALSE(h.ed->create_asset_folder(".hidden").ok());
    CHECK_FALSE(h.ed->create_asset_folder("a:b").ok());
    h.ed->begin_new_folder("levels");
    h.frames(2); // the New Folder dialog draws
    std::ofstream(h.ed->project()->assets_dir() / "levels" / "forest" / "notes.txt") << "x";
    // ADR-1051: a folder holding files asks first, then moves to the Trash as one entry.
    h.ed->begin_delete_folder("levels");
    CHECK(h.ed->pending_folder_delete() == "levels");
    CHECK(h.ed->pending_folder_delete_users().empty());
    h.frames(2); // the Delete Folder dialog draws
    const std::size_t trashed_before = h.ed->trash_entries().size();
    REQUIRE(h.ed->delete_asset_folder("levels").ok());
    CHECK_FALSE(sfs::exists(h.ed->project()->assets_dir() / "levels"));
    {
        const auto trash = h.ed->trash_entries();
        REQUIRE(trash.size() == trashed_before + 1);
        CHECK(trash[0].folder);
        CHECK(trash[0].original_path == "levels");
        h.ed->open_trash();
        h.frames(2); // the Trash lists the folder entry
        REQUIRE(h.ed->restore_trashed(trash[0].id).ok());
    }
    CHECK(sfs::exists(h.ed->project()->assets_dir() / "levels" / "forest" / "notes.txt"));
    // The open scene's folder is refused rather than pulled out from under the editor.
    if (const std::string open = h.ed->scene_path(); open.find('/') != std::string::npos &&
                                         sfs::is_directory(h.ed->project()->assets_dir() / open.substr(0, open.find('/')))) {
        const auto refused = h.ed->delete_asset_folder(open.substr(0, open.find('/')));
        REQUIRE_FALSE(refused.ok());
        CHECK(refused.error().message.find("open scene") != std::string::npos);
    }
    REQUIRE(h.ed->delete_asset_folder("levels").ok()); // back to the Trash for the rest of the test
    REQUIRE(h.ed->create_asset_folder("empty/inner").ok());
    h.ed->begin_delete_folder("empty"); // only empty sub-folders: removed straight away, no dialog
    CHECK(h.ed->pending_folder_delete().empty());
    CHECK(h.ed->asset_folder().empty());
    CHECK_FALSE(sfs::exists(h.ed->project()->assets_dir() / "empty"));
    {
        const auto now = h.ed->asset_folders();
        CHECK(std::ranges::find(now, "levels") == now.end());
        CHECK(std::ranges::find(now, "empty") == now.end());
    }
    h.ed->set_asset_folder("");

    // One type, or a search by name or by type name.
    h.ed->set_asset_kind_filter(assets::AssetKind::Model);
    const std::size_t models = h.ed->asset_rows();
    CHECK(models > 0);
    CHECK(models < total);
    h.ed->set_asset_kind_filter(std::nullopt);
    h.ed->set_asset_filter("3D MODEL");
    CHECK(h.ed->asset_rows() == models);
    h.ed->set_asset_filter(".GLB");
    const std::size_t glb = h.ed->asset_rows();
    h.ed->set_asset_filter(".glb");
    CHECK(h.ed->asset_rows() == glb);
    h.frames(2); // list view with results

    h.ed->set_asset_filter("no asset is called this");
    CHECK(h.ed->asset_rows() == 0);
    h.frames(2); // "Nothing matches" state
    h.ed->set_asset_view(true, 64);
    h.frames(2);
    h.ed->set_asset_filter("");
    CHECK(h.ed->asset_rows() == total);
    h.frames(2); // grid view with the folder list
}

TEST_CASE("studio import: dropped files are copied into the right folders and imported") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Drop Game", "Drop Game", "2d").ok());
    h.frames(2);
    const sfs::path outside = h.dir / "Downloads";
    sfs::create_directories(outside / "pack" / "more");
    std::ofstream(outside / "hello.luau") << "print('hello')\n";
    std::ofstream(outside / "hero.dae") << "not really";
    // An .obj brings its material library and the textures that library names (ADR-0173).
    std::ofstream(outside / "crate.obj") << "mtllib crate.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl Wood\nf 1 2 3\n";
    std::ofstream(outside / "crate.mtl") << "newmtl Wood\nKd 1 1 1\nmap_Kd -bm 1 tex/wood.png\nmap_Bump ../secret.png\n";
    sfs::create_directories(outside / "tex");
    std::ofstream(outside / "tex" / "wood.png") << "png?";
    std::ofstream(outside / "pack" / "a.luau") << "return 1\n";
    std::ofstream(outside / "pack" / "more" / "b.luau") << "return 2\n";
    // A .gltf with an outside buffer and texture, plus a data: URI and an escaping path that are ignored.
    std::ofstream(outside / "ship.gltf")
        << R"({"asset":{"version":"2.0"},"buffers":[{"uri":"ship%20data.bin","byteLength":4},)"
        << R"({"uri":"data:application/octet-stream;base64,AAAA","byteLength":3}],)"
        << R"("images":[{"uri":"tex/hull.png"},{"uri":"../secret.png"}]})";
    std::ofstream(outside / "ship data.bin") << "abcd";
    sfs::create_directories(outside / "tex");
    std::ofstream(outside / "tex" / "hull.png") << "png?";

    const auto r = h.ed->import_files({outside / "hello.luau", outside / "hero.dae", outside / "pack",
                                       outside / "ship.gltf", outside / "missing.png", outside / "crate.obj"});
    const sfs::path assets = h.dir / "Drop Game" / "assets";
    CHECK(sfs::exists(assets / "scripts" / "hello.luau"));
    CHECK(sfs::exists(assets / "pack" / "more" / "b.luau"));
    CHECK(sfs::exists(assets / "models" / "ship" / "ship.gltf"));
    CHECK(sfs::exists(assets / "models" / "ship" / "ship data.bin"));
    CHECK(sfs::exists(assets / "models" / "ship" / "tex" / "hull.png"));
    CHECK_FALSE(sfs::exists(assets / "models" / "secret.png"));
    CHECK(sfs::exists(assets / "models" / "crate" / "crate.obj"));
    CHECK(sfs::exists(assets / "models" / "crate" / "crate.mtl"));
    CHECK(sfs::exists(assets / "models" / "crate" / "tex" / "wood.png"));
    const auto added = [&](std::string_view p) {
        return std::find(r.added.begin(), r.added.end(), p) != r.added.end();
    };
    CHECK(added("scripts/hello.luau"));
    CHECK(added("pack/a.luau"));
    CHECK(added("pack/more/b.luau"));
    CHECK(added("models/ship/ship.gltf"));
    CHECK(added("models/crate/crate.obj"));
    // Unsupported and missing files are explained, not silently dropped.
    const auto said = [&](std::string_view needle) {
        return std::any_of(r.skipped.begin(), r.skipped.end(),
                           [&](const std::string& s) { return s.find(needle) != std::string::npos; });
    };
    CHECK(said("hero.dae"));
    CHECK(said("missing.png"));
    // Dropped models and textures cook on the background import queue (ADR-0189): the broken
    // glTF fails there, with its reason, instead of blocking the drop.
    REQUIRE(h.ed->import_queue() != nullptr);
    CHECK(h.ed->wait_for_imports(std::chrono::minutes(2)));
    {
        const auto items = h.ed->import_queue()->items();
        const auto ship = std::find_if(items.begin(), items.end(),
                                       [](const assets::ImportItem& i) { return i.path == "models/ship/ship.gltf"; });
        REQUIRE(ship != items.end());
        CHECK(ship->state == assets::ImportState::Failed);
        CHECK_FALSE(ship->error.empty());
    }

    // Same name again: a second copy, not an overwrite. Files already in the project are left alone.
    const auto again = h.ed->import_files({outside / "hello.luau", assets / "scripts" / "hello.luau"});
    CHECK(again.added == std::vector<std::string>{"scripts/hello 2.luau"});
    REQUIRE(again.skipped.size() == 1);
    CHECK(again.skipped[0].find("already in this project") != std::string::npos);

    // With a folder picked in the Assets panel, files go there.
    h.ed->set_asset_folder("pack");
    const auto into = h.ed->import_files({outside / "pack" / "a.luau"});
    CHECK(into.added == std::vector<std::string>{"pack/a 2.luau"});
    h.frames(2);
}

TEST_CASE("studio guide: interface size, Getting Started steps, help search, undo history") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    CHECK(h.ed->ui_scale() == doctest::Approx(1.0f));
    REQUIRE(h.ed->create_project(h.dir / "Guide", "Guide", "3d").ok());
    h.frames(2);
    ImGui::SetCurrentContext(h.ui->imgui());
    const float pad = ImGui::GetStyle().FramePadding.y;

    // Interface size: rescales fonts and spacing from the unscaled theme, steps through the
    // presets, clamps, and is saved for the next session.
    h.ed->set_ui_scale(1.3f);
    h.frames(2);
    ImGui::SetCurrentContext(h.ui->imgui());
    CHECK(ImGui::GetStyle().FontScaleMain == doctest::Approx(1.3f));
    CHECK(ImGui::GetStyle().FramePadding.y > pad); // ImGui rounds scaled sizes down to whole pixels
    h.ed->step_ui_scale(1);
    CHECK(h.ed->ui_scale() == doctest::Approx(1.5f));
    h.ed->step_ui_scale(-1);
    CHECK(h.ed->ui_scale() == doctest::Approx(1.3f));
    h.ed->set_ui_scale(10.0f);
    CHECK(h.ed->ui_scale() == doctest::Approx(editor::kMaxUiScale));
    h.ed->set_ui_scale(1.15f);
    {
        auto text = fs::read_text(h.ed->preferences_file());
        REQUIRE(text);
        auto doc = json::parse(text.value());
        REQUIRE(doc);
        CHECK(doc.value()["ui_scale"].as_float() == doctest::Approx(1.15f));
    }
    h.ed->step_ui_scale(0);
    CHECK(h.ed->ui_scale() == doctest::Approx(1.0f));
    h.frames(2);
    ImGui::SetCurrentContext(h.ui->imgui());
    CHECK(ImGui::GetStyle().FramePadding.y == doctest::Approx(pad)); // no compounding

    // Getting Started opens with a new user's first project; steps tick off from real actions.
    CHECK(h.ed->panel_open(editor::Panel::GettingStarted));
    CHECK(h.ed->guide_done_count() == 0);
    h.ed->run_guide_step(editor::GuideStep::AddObject);
    h.frames(1);
    CHECK(h.ed->guide_done(editor::GuideStep::AddObject));
    CHECK_FALSE(h.ed->guide_done(editor::GuideStep::MoveObject));
    h.ed->run_guide_step(editor::GuideStep::MoveObject);
    h.frames(1);
    CHECK(h.ed->guide_done(editor::GuideStep::MoveObject));
    h.ed->run_guide_step(editor::GuideStep::EditSetting);
    h.frames(1);
    CHECK(h.ed->guide_done(editor::GuideStep::EditSetting));
    const scene::Entity cube = h.ed->selected();
    REQUIRE_FALSE(cube.is_null());
    const Uuid cube_id = h.ed->edit_scene().uuid(cube);
    CHECK(h.ed->edit_scene().world().get<physics::RigidBodyComponent>(cube) != nullptr);
    CHECK(editor::guide_step_order()[3] == editor::GuideStep::AddBehaviour);
    h.ed->run_guide_step(editor::GuideStep::AddBehaviour);
    h.frames(1);
    CHECK(h.ed->guide_done(editor::GuideStep::AddBehaviour));
    CHECK(h.ed->edit_scene().world().get<script::PatrolComponent>(cube) != nullptr);
    h.ed->run_guide_step(editor::GuideStep::Play);
    h.frames(2);
    CHECK(h.ed->guide_done(editor::GuideStep::Play));
    h.ed->stop();
    h.ed->run_guide_step(editor::GuideStep::Save);
    CHECK(h.ed->guide_done(editor::GuideStep::Save));
    CHECK_FALSE(h.ed->guide_done(editor::GuideStep::Export));
    CHECK(h.ed->guide_done_count() == 6);
    h.frames(2); // the checklist draws with progress

    // Undo History: jump back to before every edit and forward again.
    const std::size_t edits = h.ed->undo_stack().size();
    REQUIRE(edits >= 3);
    CHECK(h.ed->undo_to(-1));
    CHECK(h.ed->undo_stack().position() == 0);
    CHECK(h.ed->edit_scene().find(cube_id).is_null());
    CHECK(h.ed->undo_to(static_cast<std::ptrdiff_t>(edits) - 1));
    CHECK(h.ed->undo_stack().position() == edits);
    CHECK_FALSE(h.ed->undo_to(static_cast<std::ptrdiff_t>(edits)));
    h.ed->show_panel(editor::Panel::History);
    h.frames(2);
    ImGui::SetCurrentContext(h.ui->imgui());
    CHECK(ImGui::FindWindowByName("Undo History") != nullptr);

    // Hiding keeps progress; restarting clears it and shows the checklist again.
    h.ed->dismiss_guide();
    CHECK_FALSE(h.ed->panel_open(editor::Panel::GettingStarted));
    CHECK(h.ed->guide_dismissed());
    h.ed->reset_guide();
    CHECK(h.ed->guide_done_count() == 0);
    CHECK(h.ed->panel_open(editor::Panel::GettingStarted));

    // Help: every topic for an empty search, word search over titles, bodies and keywords.
    CHECK(editor::find_help_topics("").size() == editor::help_topics().size());
    const auto ragdoll = editor::find_help_topics("ragdoll");
    REQUIRE_FALSE(ragdoll.empty());
    CHECK(std::string_view(ragdoll.front()->title) == "Physics and ragdolls");
    CHECK(std::string_view(editor::find_help_topics("bigger text")[0]->title) == "Make the Studio bigger or smaller");
    const auto bt_help = editor::find_help_topics("behaviour tree");
    REQUIRE_FALSE(bt_help.empty());
    CHECK(std::string_view(bt_help.front()->title) == "Behaviour trees: smarter enemies");
    CHECK(editor::find_help_topics("qqqzzz").empty());
    h.ed->open_help("Keyboard shortcuts");
    h.ed->show_panel(editor::Panel::ProjectSettings);
    h.frames(3);
    ImGui::SetCurrentContext(h.ui->imgui());
    CHECK(h.ed->panel_open(editor::Panel::Help));
    CHECK(ImGui::FindWindowByName("Help") != nullptr);
    CHECK(ImGui::FindWindowByName("Project Settings") != nullptr);
}

TEST_CASE("studio guide: in a 2D scene the steps make a sprite with 2D physics") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Guide2D", "Guide2D", "2d").ok());
    h.frames(2);
    h.ed->run_guide_step(editor::GuideStep::AddObject);
    h.frames(2); // the checklist draws its 2D wording
    CHECK(h.ed->guide_done(editor::GuideStep::AddObject));
    const scene::Entity e = h.ed->selected();
    REQUIRE_FALSE(e.is_null());
    CHECK(h.ed->edit_scene().world().get<scene::SpriteComponent>(e) != nullptr);
    CHECK(h.ed->edit_scene().world().get<scene::MeshRendererComponent>(e) == nullptr);
    h.ed->run_guide_step(editor::GuideStep::EditSetting);
    h.frames(1);
    CHECK(h.ed->edit_scene().world().get<physics::RigidBody2DComponent>(e) != nullptr);
}

TEST_CASE("studio roles: Make it a Player, Enemy, Coin or Goal in one undoable click") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Roles", "Roles", "3d").ok());
    h.frames(2);
    auto& s = h.ed->edit_scene();
    auto& w = s.world();
    // The 3D template has no behaviours yet: making a player adds movement, health, Game Rules
    // and a camera that follows it.
    CHECK(w.count<script::GameRulesComponent>() == 0);
    const scene::Entity cube = h.ed->create_entity(editor::Primitive::Cube);
    h.ed->select(cube);
    const std::size_t edits = h.ed->undo_stack().size();
    CHECK(h.ed->make_role(cube, editor::Role::Player));
    CHECK(h.ed->undo_stack().size() == edits + 1);
    CHECK(w.get<scene::Name>(cube)->value == "Player");
    CHECK(w.get<script::TopDownMovementComponent>(cube));
    CHECK(w.get<script::HealthComponent>(cube)->on_death == script::DeathAction::Respawn);
    CHECK(w.count<script::GameRulesComponent>() == 1);
    CHECK(w.count<script::CameraFollowComponent>() == 1);
    CHECK(h.ed->guide_done(editor::GuideStep::AddBehaviour));
    CHECK_FALSE(h.ed->make_role(cube, editor::Role::Player)); // nothing left to add
    h.frames(2); // the Inspector draws the buttons
    // One undo takes it all back.
    h.ed->undo();
    CHECK_FALSE(w.get<script::TopDownMovementComponent>(cube));
    CHECK(w.count<script::GameRulesComponent>() == 0);
    CHECK(w.count<script::CameraFollowComponent>() == 0);
    CHECK(w.get<scene::Name>(cube)->value == "Cube");
    h.ed->redo();
    CHECK(w.get<script::TopDownMovementComponent>(cube));
    // The other roles.
    const scene::Entity enemy = h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->make_role(enemy, editor::Role::Enemy));
    CHECK(w.get<script::HazardComponent>(enemy)->stompable);
    CHECK(w.get<script::PatrolComponent>(enemy));
    CHECK(w.get<script::HealthComponent>(enemy)->max == doctest::Approx(1));
    const scene::Entity coin = h.ed->create_entity(editor::Primitive::Sphere);
    CHECK(h.ed->make_role(coin, editor::Role::Coin));
    CHECK(w.get<script::CollectibleComponent>(coin));
    CHECK(w.get<gameplay::RotatorComponent>(coin));
    const scene::Entity goal = h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->make_role(goal, editor::Role::Goal));
    CHECK(w.get<script::GoalComponent>(goal));
    CHECK(w.get<scene::Name>(goal)->value == "Goal");
    CHECK(w.count<script::GameRulesComponent>() == 1); // reused, not duplicated
    const scene::Entity lift = h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->make_role(lift, editor::Role::MovingPlatform));
    CHECK(w.get<script::MovingPlatformComponent>(lift));
    CHECK(w.get<scene::Name>(lift)->value == "Platform");
    const scene::Entity door = h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->make_role(door, editor::Role::Door));
    CHECK(w.get<script::TriggerComponent>(door)->required_item == "Key");
    CHECK(w.get<physics::ColliderComponent>(door));
    // An animated prop (a Gamut Library door) becomes a Press-E door that swings open (ADR-0288).
    const scene::Entity gate = h.ed->create_entity(editor::Primitive::Cube);
    const scene::Entity gate_mesh = h.ed->active_scene().create("Gate Mesh", gate);
    w.add<animation::AnimatorComponent>(gate_mesh);
    CHECK(h.ed->make_role(gate, editor::Role::Door));
    CHECK(w.get<script::TriggerComponent>(gate)->action == script::TriggerAction::Animate);
    CHECK(w.get<script::TriggerComponent>(gate)->press_to_use);
    CHECK(w.get<script::TriggerComponent>(gate)->required_item.empty());
    const scene::Entity key = h.ed->create_entity(editor::Primitive::Sphere);
    CHECK(h.ed->make_role(key, editor::Role::Key));
    CHECK(w.get<script::CollectibleComponent>(key)->item == "Key");
    const scene::Entity sign = h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->make_role(sign, editor::Role::Sign));
    CHECK_FALSE(w.get<script::TriggerComponent>(sign)->message.empty());
    const scene::Entity pad = h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->make_role(pad, editor::Role::JumpPad));
    CHECK(w.get<script::JumpPadComponent>(pad));
    const scene::Entity lever = h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->make_role(lever, editor::Role::Switch));
    CHECK(w.get<script::TriggerComponent>(lever)->press_to_use);
    CHECK(w.get<script::TriggerComponent>(lever)->target == "Platform");
    const scene::Entity npc = h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->make_role(npc, editor::Role::Talker));
    CHECK(w.get<script::TriggerComponent>(npc)->press_to_use);
    CHECK(w.get<script::TriggerComponent>(npc)->message.find('|') != std::string::npos);
    // Horror and first-person roles (ADR-0343): a first-person player brings its own eyes.
    const scene::Entity fpp = h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->make_role(fpp, editor::Role::FirstPersonPlayer));
    CHECK(w.has<script::FirstPersonMovementComponent>(fpp));
    CHECK_FALSE(w.has<script::TopDownMovementComponent>(fpp));
    scene::Entity eyes;
    for (const scene::Entity c : h.ed->edit_scene().children(fpp))
        if (w.has<scene::CameraComponent>(c)) eyes = c;
    REQUIRE_FALSE(eyes.is_null());
    CHECK(w.get<scene::CameraComponent>(eyes)->primary);
    const scene::Entity torch = h.ed->create_entity(editor::Primitive::Empty);
    CHECK(h.ed->make_role(torch, editor::Role::Flashlight));
    CHECK(w.get<scene::LightComponent>(torch)->type == scene::LightComponent::Type::Spot);
    CHECK(w.has<script::FlashlightComponent>(torch));
    const scene::Entity bulb = h.ed->create_entity(editor::Primitive::Empty);
    CHECK(h.ed->make_role(bulb, editor::Role::FlickeringLight));
    CHECK(w.has<script::LightFlickerComponent>(bulb));
    const scene::Entity cell = h.ed->create_entity(editor::Primitive::Sphere);
    CHECK(h.ed->make_role(cell, editor::Role::Battery));
    CHECK(w.get<script::CollectibleComponent>(cell)->kind == script::CollectibleKind::Battery);
    const scene::Entity scare = h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->make_role(scare, editor::Role::Scare));
    CHECK(w.get<script::TriggerComponent>(scare)->action == script::TriggerAction::Show);
    CHECK_FALSE(w.get<scene::MeshRendererComponent>(scare)->visible);
    h.ed->select(goal);
    h.frames(2);
}

TEST_CASE("studio lessons: a first 2D game built step by step, played to the goal and saved") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Lesson", "Lesson", "2d").ok());
    h.frames(2);
    REQUIRE(h.ed->start_lesson(editor::Lesson::First2D));
    CHECK(h.ed->lesson() == editor::Lesson::First2D);
    CHECK(h.ed->scene_path() == "scenes/lesson_2d.vscene");
    CHECK(runtime::scene_view_mode(h.ed->edit_scene()) == runtime::ViewMode::TwoD);
    CHECK(h.ed->lesson_step() == 0);
    h.frames(2); // the lesson draws in the Getting Started panel
    // Steps 1-5 with their "do it for me" buttons.
    for (std::size_t i = 0; i < 5; ++i) {
        CAPTURE(i);
        h.ed->run_lesson_step();
        h.frames(1);
        CHECK(h.ed->lesson_step() == i + 1);
    }
    auto& w = h.ed->edit_scene().world();
    CHECK(w.count<script::PlatformerMovementComponent>() == 1);
    CHECK(w.count<script::CollectibleComponent>() == 1);
    CHECK(w.count<script::GoalComponent>() == 1);
    CHECK(w.count<script::GameRulesComponent>() == 1);
    // Play: walk the player to the goal.
    h.ed->run_lesson_step();
    REQUIRE(h.ed->play_state() == editor::PlayState::Playing);
    h.frames(30); // the player lands on the floor
    auto& ps = h.ed->active_scene();
    const scene::Entity player = ps.find_by_name("Player");
    REQUIRE_FALSE(player.is_null());
    CHECK(ps.world().get<scene::Transform>(player)->position.y > -3.0f); // standing on the floor
    ps.world().get<scene::Transform>(player)->position = {7.2f, -2.5f, 0};
    for (int i = 0; i < 120 && h.ed->lesson_step() < 6; ++i) h.frames(1);
    CHECK(h.ed->lesson_step() == 6);
    h.ed->stop();
    h.ed->run_lesson_step(); // save
    h.frames(1);
    CHECK(h.ed->lesson_step() == editor::lesson_step_count());
    CHECK(std::filesystem::exists(h.dir / "Lesson" / "scenes" / "lesson_2d.vscene"));
    h.frames(2);
    h.ed->stop_lesson();
    CHECK(h.ed->lesson() == editor::Lesson::None);

    // A second lesson gets its own scene file; steps also tick off from the user's own edits.
    REQUIRE(h.ed->start_lesson(editor::Lesson::First3D));
    CHECK(h.ed->scene_path() == "scenes/lesson_3d.vscene");
    const scene::Entity floor = h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE(h.ed->add_component(floor, "Collider"));
    h.ed->edit_scene().world().get<scene::Transform>(floor)->position = {0, -0.5f, 0};
    h.ed->edit_scene().world().get<scene::Transform>(floor)->scale = {6, 1, 22};
    h.frames(1);
    CHECK(h.ed->lesson_step() == 1);
    const scene::Entity hero = h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE(h.ed->make_role(hero, editor::Role::Player));
    h.ed->edit_scene().world().get<scene::Transform>(hero)->position = {0, 1, 8};
    h.frames(1);
    CHECK(h.ed->lesson_step() == 2);
    for (int i = 0; i < 3; ++i) h.ed->run_lesson_step(); // coin, enemy, goal
    h.frames(1);
    CHECK(h.ed->lesson_step() == 5);
    h.ed->run_lesson_step();
    REQUIRE(h.ed->play_state() == editor::PlayState::Playing);
    h.frames(40);
    {
        auto& s3 = h.ed->active_scene();
        const scene::Entity p = s3.find_by_name("Player");
        REQUIRE_FALSE(p.is_null());
        CHECK(s3.world().get<scene::Transform>(p)->position.y > -0.2f); // stands on the floor
        s3.world().get<scene::Transform>(p)->position = {0, 0.6f, -8.2f}; // the goal, ahead of the camera
    }
    for (int i = 0; i < 120 && h.ed->lesson_step() < 6; ++i) h.frames(1);
    CHECK(h.ed->lesson_step() == 6);
    h.ed->stop();
    // An unsaved, never-saved scene is not thrown away for a lesson.
    h.ed->stop_lesson();
    h.ed->new_scene();
    (void)h.ed->create_entity(editor::Primitive::Cube);
    CHECK(h.ed->dirty());
    CHECK_FALSE(h.ed->start_lesson(editor::Lesson::First2D));
}

TEST_CASE("studio: a starter character copied into a project is written whole, with no temporary file left") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "NoChar", "NoChar", "2d").ok());
    h.frames(1);
    const project::StarterCharacter* c = project::find_starter_character("mannequin_m");
    REQUIRE(c);
    const auto file = h.ed->project()->root() / std::string(c->model_path);
    std::filesystem::remove(file);
    auto uuid = h.ed->ensure_starter_character("mannequin_m");
    REQUIRE(uuid);
    const auto glb = project::starter_character_glb(*c);
    REQUIRE(std::filesystem::exists(file));
    CHECK(std::filesystem::file_size(file) == glb.size());
    for (const auto& e : std::filesystem::directory_iterator(file.parent_path())) {
        const std::string name = e.path().filename().string();
        CHECK_MESSAGE(!name.starts_with("."), name); // write_atomic's hidden staging file is gone
    }
}

TEST_CASE("studio ragdolls: Make Ragdoll on Mannequin M, behaviour buttons, undo, and the Ragdoll Lab") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Rag", "Rag", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    CHECK(h.ed->can_make_ragdoll(robot));
    CHECK_FALSE(h.ed->can_make_ragdoll(s.find_by_name("Sentry")));
    h.ed->select(robot);
    h.frames(2); // Inspector offers the Make Ragdoll card

    // The 21-joint character rig maps to 16 ragdoll body parts (Neck, Shoulders and Toes ride along).
    const std::size_t undo_before = h.ed->undo_stack().size();
    CHECK(h.ed->make_ragdoll(robot) == 16);
    CHECK(h.ed->ragdoll_bone_count(robot) == 16);
    CHECK(h.ed->undo_stack().size() == undo_before + 1);
    for (const char* bone : {"Hips", "Spine", "Chest", "Head", "UpperArm.L", "LowerArm.R", "Hand.L", "UpperLeg.R",
                             "LowerLeg.L", "Foot.R"}) {
        const scene::Entity b = s.find_by_name(bone);
        REQUIRE_FALSE(b.is_null());
        CHECK_MESSAGE(s.world().get<physics::RagdollBoneComponent>(b) != nullptr, bone);
    }
    CHECK(s.world().get<physics::RagdollBoneComponent>(s.find_by_name("Toe.L")) == nullptr);
    CHECK(h.ed->set_ragdoll_mode(robot, physics::RagdollComponent::Mode::Passive));
    CHECK(s.world().get<physics::RagdollComponent>(robot)->mode == physics::RagdollComponent::Mode::Passive);
    h.frames(2); // the behaviour buttons draw

    // Undo the behaviour change, then the ragdoll itself; redo brings both back.
    h.ed->undo();
    CHECK(s.world().get<physics::RagdollComponent>(robot)->mode == physics::RagdollComponent::Mode::Off);
    h.ed->undo();
    CHECK(s.world().get<physics::RagdollComponent>(robot) == nullptr);
    CHECK(h.ed->ragdoll_bone_count(robot) == 0);
    h.ed->redo();
    h.ed->redo();
    CHECK(h.ed->ragdoll_bone_count(robot) == 16);
    CHECK(s.world().get<physics::RagdollComponent>(robot)->mode == physics::RagdollComponent::Mode::Passive);
    CHECK(h.ed->remove_ragdoll(robot) == 17);
    CHECK(h.ed->ragdoll_bone_count(robot) == 0);
    h.ed->undo();
    CHECK(h.ed->ragdoll_bone_count(robot) == 16);

    // Ragdoll Lab: two Mannequin M ragdolls on a floor, one undo step; the limp one falls when played.
    const std::size_t entities = s.size();
    const scene::Entity lab = h.ed->add_ragdoll_lab();
    REQUIRE_FALSE(lab.is_null());
    const scene::Entity v01 = s.find_by_name("Limp Mannequin");
    const scene::Entity v02 = s.find_by_name("Powered Mannequin");
    REQUIRE_FALSE(v01.is_null());
    REQUIRE_FALSE(v02.is_null());
    CHECK(s.parent(v01) == lab);
    CHECK(h.ed->ragdoll_bone_count(v01) == 16);
    CHECK(h.ed->ragdoll_bone_count(v02) == 16);
    CHECK(s.world().get<physics::RagdollComponent>(v01)->mode == physics::RagdollComponent::Mode::Passive);
    CHECK(s.world().get<physics::RagdollComponent>(v02)->mode == physics::RagdollComponent::Mode::Powered);
    REQUIRE_FALSE(s.find_by_name("Lab Floor").is_null());
    h.ed->undo();
    CHECK(s.size() == entities);
    h.ed->redo();
    CHECK(s.size() > entities);

    // In play the limp Mannequin M's head drops towards the floor.
    const scene::Entity lab_v01 = h.ed->edit_scene().find_by_name("Limp Mannequin");
    REQUIRE_FALSE(lab_v01.is_null());
    h.ed->play();
    h.frames(2);
    scene::Scene& play = h.ed->active_scene();
    scene::Entity head;
    for (const scene::Entity c : [&] {
             std::vector<scene::Entity> all, stack{play.find_by_name("Limp Mannequin")};
             while (!stack.empty()) {
                 const scene::Entity e = stack.back();
                 stack.pop_back();
                 all.push_back(e);
                 for (const scene::Entity k : play.children(e)) stack.push_back(k);
             }
             return all;
         }())
        if (const auto* n = play.world().get<scene::Name>(c); n && n->value == "Head") head = c;
    REQUIRE_FALSE(head.is_null());
    const float y0 = play.world_matrix(head).transform_point({}).y;
    h.frames(90);
    const float y1 = play.world_matrix(head).transform_point({}).y;
    CHECK(y1 < y0 - 0.3f);
    // Get Up stands the limp mannequin back up: kinematic, and after the blend the head is high again.
    const scene::Entity play_v01 = play.find_by_name("Limp Mannequin");
    h.ed->select(play_v01);
    h.frames(2); // the Get Up button draws
    CHECK(h.ed->ragdoll_get_up(play_v01));
    CHECK(play.world().get<physics::RagdollComponent>(play_v01)->mode == physics::RagdollComponent::Mode::Kinematic);
    h.frames(60);
    CHECK(play.world_matrix(head).transform_point({}).y > y1 + 0.5f);
    h.ed->stop();
    CHECK_FALSE(h.ed->ragdoll_get_up(lab_v01)); // edit mode: nothing to stand up
}

TEST_CASE("studio skeleton: Mannequin M's skeleton card, dual quaternion skinning with undo, and a bone added as a migration") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Rig", "Rig", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->select(robot);
    h.frames(2); // the card draws and reads the skeleton
    const Uuid model = h.ed->skinned_model_of(robot);
    REQUIRE_FALSE(model.is_nil());

    // Skinning method: every skinned mesh of the character, one undo step.
    const std::size_t undo_before = h.ed->undo_stack().size();
    const std::size_t meshes = h.ed->set_skinning_method(robot, animation::SkinningMode::DualQuaternion);
    CHECK(meshes > 0);
    CHECK(h.ed->undo_stack().size() == undo_before + 1);
    std::size_t dq = 0;
    s.world().each<animation::SkinnedMeshComponent>([&](ecs::Entity, const animation::SkinnedMeshComponent& sm) {
        dq += sm.method == animation::SkinningMode::DualQuaternion ? 1 : 0;
    });
    CHECK(dq == meshes);
    h.frames(2); // renders with DQ palettes
    h.ed->undo();
    dq = 0;
    s.world().each<animation::SkinnedMeshComponent>([&](ecs::Entity, const animation::SkinnedMeshComponent& sm) {
        dq += sm.method == animation::SkinningMode::DualQuaternion ? 1 : 0;
    });
    CHECK(dq == 0);

    // Deformation check on the right forearm: DQS collapses fewer triangles than LBS.
    auto check = h.ed->check_deformation(model, "LowerArm.R", 150.0f, 110.0f);
    REQUIRE(check.ok());
    MESSAGE("LowerArm.R rolled 150 / bent 110: collapsed triangles LBS " << check->collapsed_linear << ", DQS "
                                                                         << check->collapsed_dual_quaternion << " of " << check->triangles);
    CHECK(check->collapsed_dual_quaternion <= check->collapsed_linear);
    CHECK_FALSE(h.ed->check_deformation(model, "NoSuchBone", 90, 90).ok());

    // A new bone becomes a migration next to the model; the re-imported model has it and keeps
    // every existing joint index.
    auto before = h.ed->assets()->load_model_geometry(model);
    REQUIRE(before.ok());
    assets::BoneEdit e;
    e.op = assets::BoneEdit::Op::Add;
    e.bone = "Socket.Visor";
    e.parent = "Head";
    e.translation = {0, 0.1f, 0.12f};
    e.deform = false;
    const assets::BoneEdit one[1] = {e};
    auto rel = h.ed->add_skeleton_migration(model, one, "visor socket");
    REQUIRE_MESSAGE(rel.ok(), (rel.ok() ? "" : rel.error().message));
    CHECK(rel->ends_with(".rig2.vrig"));
    CHECK(std::filesystem::exists(h.ed->assets()->assets_dir() / fs::Path(*rel)));
    auto after = h.ed->assets()->load_model_geometry(model);
    REQUIRE(after.ok());
    CHECK(assets::describe_skeleton(*after).find("Socket.Visor"));
    CHECK(assets::check_skeleton_compatibility(*before, *after).ok());
    // An unsafe edit writes nothing.
    e.bone = "Head";
    const assets::BoneEdit dup[1] = {e};
    CHECK_FALSE(h.ed->add_skeleton_migration(model, dup).ok());
    CHECK_FALSE(std::filesystem::exists(h.ed->assets()->assets_dir() / fs::Path(*rel).parent_path() /
                                        (fs::Path(*rel).filename().string().replace(fs::Path(*rel).filename().string().find("rig2"), 4, "rig3"))));
    h.frames(2); // the card re-reads the migrated skeleton
}

TEST_CASE("studio skeleton: bone and weight overlays follow the pose, pose editing undoes, and a socket is saved as a migration") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Pose", "Pose", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->select(robot);
    h.ed->set_show_bones(true);
    h.ed->set_show_weights(true);
    h.frames(2); // overlays draw

    // One line per bone (minus the root) plus socket crosses, coloured by role.
    const auto lines = h.ed->skeleton_overlay_lines(robot, "Hand.R");
    CHECK(lines.size() >= 59);
    std::size_t white = 0, yellow = 0;
    for (const auto& l : lines) {
        white += (l.color.r == 1 && l.color.g == 1 && l.color.b == 1) ? 1 : 0;
        yellow += (l.color.r == 1 && l.color.g > 0.8f && l.color.b < 0.3f) ? 1 : 0;
    }
    CHECK(white == 1);
    CHECK(yellow >= 8 * 4); // 8 sockets: a line and a three-line cross each

    // Weights of Hand.R sit around the hand entity.
    const scene::Entity hand = s.find_by_name("Hand.R");
    REQUIRE_FALSE(hand.is_null());
    auto centre_of = [&](const std::vector<editor::Editor::WeightPoint>& pts) {
        math::Vec3 c{};
        float n = 0;
        for (const auto& p : pts)
            if (p.weight > 0.5f) {
                c = c + p.position;
                n += 1;
            }
        return n > 0 ? c * (1.0f / n) : math::Vec3{1e9f, 0, 0};
    };
    const auto w0 = h.ed->weight_overlay_points(robot, "Hand.R");
    REQUIRE_FALSE(w0.empty());
    CHECK(w0.size() <= 4000);
    const math::Vec3 hand_pos = s.world_matrix(hand).transform_point({});
    const math::Vec3 c0 = centre_of(w0);
    MESSAGE("Hand.R weighted centre " << c0.x << " " << c0.y << " " << c0.z << " vs joint " << hand_pos.x << " " << hand_pos.y << " " << hand_pos.z);
    CHECK(math::length(c0 - hand_pos) < 0.15f);
    const auto none = h.ed->weight_overlay_points(robot, "NoSuchBone");
    CHECK(none.size() == w0.size());
    CHECK(std::count_if(none.begin(), none.end(), [](const auto& p) { return p.weight != 0.0f; }) == 0);
    // Per-frame cost of the overlays on Mannequin M (CPU; the viewport calls both while they are on).
    {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 10; ++i) (void)h.ed->skeleton_overlay_lines(robot, "Hand.R");
        const auto t1 = std::chrono::steady_clock::now();
        for (int i = 0; i < 10; ++i) (void)h.ed->weight_overlay_points(robot, "Hand.R");
        const auto t2 = std::chrono::steady_clock::now();
        MESSAGE("overlay cost per frame: bones " << std::chrono::duration<double, std::milli>(t1 - t0).count() / 10 << " ms ("
                                                 << lines.size() << " lines), weights "
                                                 << std::chrono::duration<double, std::milli>(t2 - t1).count() / 10 << " ms ("
                                                 << w0.size() << " points)");
    }

    // Posing the forearm carries the hand's skinned vertices with it; undo puts them back.
    const std::size_t undo_before = h.ed->undo_stack().size();
    REQUIRE(h.ed->pose_bone(robot, "LowerArm.R", math::Quat::axis_angle({1, 0, 0}, 1.2f)));
    CHECK(h.ed->undo_stack().size() == undo_before + 1);
    const math::Vec3 c1 = centre_of(h.ed->weight_overlay_points(robot, "Hand.R"));
    const math::Vec3 hand_posed = s.world_matrix(hand).transform_point({});
    CHECK(math::length(c1 - c0) > 0.05f);
    CHECK(math::length(c1 - hand_posed) < 0.15f);
    h.frames(2);
    h.ed->undo();
    CHECK(math::length(centre_of(h.ed->weight_overlay_points(robot, "Hand.R")) - c0) < 1e-4f);
    CHECK_FALSE(h.ed->pose_bone(robot, "NoSuchBone", {}));

    // Reset pose restores rest transforms in one step.
    REQUIRE(h.ed->pose_bone(robot, "Head", math::Quat::axis_angle({0, 1, 0}, 0.7f)));
    REQUIRE(h.ed->pose_bone(robot, "UpperLeg.L", math::Quat::axis_angle({1, 0, 0}, -0.9f)));
    CHECK(h.ed->reset_skeleton_pose(robot) >= 2);
    CHECK(h.ed->reset_skeleton_pose(robot) == 0);

    // Socket editing: move the right-hand socket in the scene and save it into the model.
    const Uuid model = h.ed->skinned_model_of(robot);
    const scene::Entity sock = s.find_by_name("Socket.Hand.R");
    REQUIRE_FALSE(sock.is_null());
    s.world().get<scene::Transform>(sock)->position = s.world().get<scene::Transform>(sock)->position + math::Vec3{0, 0.04f, 0};
    const math::Vec3 wanted = s.world().get<scene::Transform>(sock)->position;
    auto rel = h.ed->save_socket_transform(robot, "Socket.Hand.R");
    REQUIRE_MESSAGE(rel.ok(), (rel.ok() ? "" : rel.error().message));
    CHECK(rel->ends_with(".vrig"));
    auto after = h.ed->assets()->load_model_geometry(model);
    REQUIRE(after.ok());
    bool found = false;
    for (const auto& n : after->nodes)
        if (n.name == "Socket.Hand.R") {
            found = true;
            CHECK(math::length(n.translation - wanted) < 1e-5f);
        }
    CHECK(found);
    // Joints cannot be moved this way.
    CHECK_FALSE(h.ed->save_socket_transform(robot, "Hand.R").ok());
    h.frames(2); // overlays re-read the migrated model
    CHECK(h.ed->skeleton_overlay_lines(robot).size() == lines.size());
}

TEST_CASE("studio skeleton: a twist corrective is baked into Mannequin M's import settings and refused when unsafe") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Correct", "Correct", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->select(robot);
    h.frames(2);
    const Uuid model = h.ed->skinned_model_of(robot);
    REQUIRE_FALSE(model.is_nil());

    assets::CorrectiveSettings c;
    c.joint = "LowerArm.R";
    c.axis = {0, 1, 0}; // twist
    c.degrees = 150.0f;
    auto r = h.ed->add_corrective(model, c);
    REQUIRE_MESSAGE(r.ok(), (r.ok() ? "" : r.error().message));
    MESSAGE("Studio corrective " << r->morph << ": " << r->vertices << " vertices, max offset " << r->max_offset
                                 << " m, residual " << r->max_residual << " m");
    CHECK(r->baked);
    CHECK(r->morphs.size() == 3);
    CHECK(r->vertices > 0);
    CHECK(r->max_residual < 1e-3f);
    // The re-imported model carries the shapes and their drivers; the settings list the corrective.
    auto after = h.ed->assets()->load_model_geometry(model);
    REQUIRE(after.ok());
    std::size_t drivers = 0;
    for (const auto& skin : after->skins) drivers += skin.correctives.size();
    CHECK(drivers == 3);
    const assets::AssetRecord* rec = h.ed->assets()->find(model);
    REQUIRE(rec);
    CHECK(assets::ModelImportSettings::from_json(rec->settings).correctives.size() == 1);
    // The same corrective again is refused and leaves the settings alone; so is a socket.
    CHECK_FALSE(h.ed->add_corrective(model, c).ok());
    c.joint = "Socket.Hand.R";
    CHECK_FALSE(h.ed->add_corrective(model, c).ok());
    CHECK(assets::ModelImportSettings::from_json(h.ed->assets()->find(model)->settings).correctives.size() == 1);
    // Twisting the forearm in the scene renders with the corrective active.
    REQUIRE(h.ed->pose_bone(robot, "LowerArm.R", math::Quat::axis_angle({0, 1, 0}, 2.6f)));
    h.frames(3);
}

TEST_CASE("studio feet: Add Foot Placement on Mannequin M, undo, foot locking, and the IK overlay in play") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Feet", "Feet", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->select(robot);
    h.frames(2); // the "Feet on the ground" card offers Add Foot Placement

    const std::size_t undo_before = h.ed->undo_stack().size();
    CHECK(h.ed->add_foot_placement(robot) == 2); // Foot.L and Foot.R; the toes ride along
    CHECK(h.ed->undo_stack().size() == undo_before + 1);
    CHECK(h.ed->foot_contact_count(robot) == 2);
    const auto* fp = s.world().get<animation::FootPlacementComponent>(robot);
    REQUIRE(fp);
    const scene::Entity hips = s.find(fp->pelvis);
    REQUIRE_FALSE(hips.is_null());
    CHECK(s.world().get<scene::Name>(hips)->value == "Hips");
    for (const char* foot : {"Foot.L", "Foot.R"}) {
        const scene::Entity f = s.find_by_name(foot);
        REQUIRE_FALSE(f.is_null());
        CHECK_MESSAGE(s.world().get<animation::FootContactComponent>(f) != nullptr, foot);
        CHECK_MESSAGE(s.world().get<animation::IkConstraintComponent>(f) != nullptr, foot);
    }
    h.frames(2); // the card shows the feet and the locking toggle
    CHECK(h.ed->set_foot_locking(robot, false));
    CHECK_FALSE(s.world().get<animation::FootPlacementComponent>(robot)->lock_feet);
    h.ed->undo();
    CHECK(s.world().get<animation::FootPlacementComponent>(robot)->lock_feet);
    h.ed->undo();
    CHECK(s.world().get<animation::FootPlacementComponent>(robot) == nullptr);
    CHECK(h.ed->foot_contact_count(robot) == 0);
    CHECK(s.world().get<animation::IkConstraintComponent>(s.find_by_name("Foot.L")) == nullptr);
    h.ed->redo();
    CHECK(h.ed->foot_contact_count(robot) == 2);

    // The overlay: IK chains in edit mode; in play the foot probes and ground points are added.
    h.ed->set_show_ik(true);
    const std::size_t edit_lines = h.ed->ik_overlay_lines().size();
    CHECK(edit_lines >= 2 * (2 + 3)); // two chains of two bones plus target crosses
    h.ed->play();
    h.frames(10);
    CHECK(h.ed->ik_overlay_lines().size() > edit_lines);
    h.ed->stop();
    h.ed->set_show_ik(false);
    CHECK(h.ed->remove_foot_placement(robot) == 5);
    h.ed->undo();
    CHECK(h.ed->foot_contact_count(robot) == 2);
}

TEST_CASE("studio IK rig: Add IK Rig on Mannequin M, undo, live posing by moving a target, Keep Pose (ADR-0487)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "IkRig", "IkRig", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->select(robot);
    h.frames(2); // the "IK rig" card offers Add IK Rig
    const scene::Entity hand = s.find_by_name("Hand.L");
    REQUIRE_FALSE(hand.is_null());
    const math::Quat hand_rest = s.world().get<scene::Transform>(hand)->rotation;
    const math::Quat arm_rest = s.world().get<scene::Transform>(s.parent(hand))->rotation;

    const std::size_t undo_before = h.ed->undo_stack().size();
    const animation::IkRigReport r = h.ed->add_ik_rig(robot);
    CHECK(r.constraints >= 4); // both hands and feet (and the head when the robot has one)
    CHECK(h.ed->undo_stack().size() == undo_before + 1);
    CHECK(h.ed->has_ik_rig(robot));
    h.ed->undo();
    CHECK_FALSE(h.ed->has_ik_rig(robot));
    CHECK(s.world().get<animation::IkConstraintComponent>(s.find_by_name("Hand.L")) == nullptr);
    CHECK(s.find_by_name("IK Target Hand.L").is_null());
    h.ed->redo();
    REQUIRE(h.ed->has_ik_rig(robot));
    h.frames(2); // the card lists the targets
    const scene::Entity target = s.find_by_name("IK Target Hand.L");
    REQUIRE_FALSE(target.is_null());

    // Selecting the target poses the robot live; moving it pulls the hand along.
    h.ed->select(target);
    h.frames(1);
    CHECK(h.ed->ik_posing_root() == robot);
    const math::Vec3 start = s.world_matrix(target).transform_point({});
    const math::Vec3 goal = start + math::Vec3{0, 0.12f, 0.12f};
    s.world().get<scene::Transform>(target)->position += math::Vec3{0, 0.12f, 0.12f}; // parent is unscaled
    h.frames(2);
    s.update_transforms();
    const math::Vec3 reached = s.world_matrix(s.find_by_name("Hand.L")).transform_point({});
    CHECK(math::length(reached - goal) < 0.03f);
    CHECK_FALSE(s.world().get<scene::Transform>(s.parent(s.find_by_name("Hand.L")))->rotation == arm_rest);

    // Leaving the character restores the authored pose: posing never edits the bones.
    h.ed->select(scene::kNullEntity);
    h.frames(1);
    CHECK(h.ed->ik_posing_root().is_null());
    CHECK(s.world().get<scene::Transform>(s.find_by_name("Hand.L"))->rotation == hand_rest);
    CHECK(s.world().get<scene::Transform>(s.parent(s.find_by_name("Hand.L")))->rotation == arm_rest);

    // Keep Pose writes the solved pose as one undo step; undo returns the authored pose.
    h.ed->select(target);
    h.frames(2);
    const std::size_t undo_pose = h.ed->undo_stack().size();
    CHECK(h.ed->keep_ik_pose());
    CHECK(h.ed->undo_stack().size() == undo_pose + 1);
    h.ed->select(scene::kNullEntity);
    h.frames(1);
    CHECK_FALSE(s.world().get<scene::Transform>(s.parent(s.find_by_name("Hand.L")))->rotation == arm_rest);
    h.ed->undo();
    CHECK(s.world().get<scene::Transform>(s.parent(s.find_by_name("Hand.L")))->rotation == arm_rest);

    // Turning live posing off, or pressing Play, stops posing.
    h.ed->select(target);
    h.frames(1);
    CHECK(h.ed->ik_posing_root() == robot);
    h.ed->set_ik_posing_enabled(false);
    h.frames(1);
    CHECK(h.ed->ik_posing_root().is_null());
    CHECK(s.world().get<scene::Transform>(s.parent(s.find_by_name("Hand.L")))->rotation == arm_rest);
    h.ed->set_ik_posing_enabled(true);
    h.frames(1);
    h.ed->play();
    h.frames(3);
    CHECK(h.ed->ik_posing_root().is_null());
    h.ed->stop();
    h.frames(1);

    // Remove takes the rig and its constraints in one undo step.
    CHECK(h.ed->remove_ik_rig(robot) == r.constraints);
    CHECK_FALSE(h.ed->has_ik_rig(robot));
    h.ed->undo();
    CHECK(h.ed->has_ik_rig(robot));
}

TEST_CASE("studio physics layers: the project collision matrix applies in Play (ADR-0505)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Layers", "Layers", "3d").ok());
    h.frames(2);
    auto& ps = h.ed->project()->settings();
    ps.physics_layer_names[1] = "Floor";
    ps.physics_layer_names[2] = "Ghosts";
    project::set_physics_layers_collide(ps, 1, 2, false);
    REQUIRE(h.ed->project()->save().ok());
    h.ed->show_panel(editor::Panel::ProjectSettings);
    h.frames(2); // the Physics section draws the names and the matrix
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity floor = s.create("Floor");
    s.world().get<scene::Transform>(floor)->position = {200, -0.5f, 0}; // away from the template's own ground
    physics::ColliderComponent fc;
    fc.size = {20, 1, 20};
    fc.layer = 1;
    s.world().add<physics::ColliderComponent>(floor, fc);
    const scene::Entity ghost = s.create("Ghost");
    s.world().get<scene::Transform>(ghost)->position = {200, 2, 0};
    physics::ColliderComponent gc;
    gc.layer = 2;
    s.world().add<physics::ColliderComponent>(ghost, gc);
    s.world().add<physics::RigidBodyComponent>(ghost, physics::RigidBodyComponent{});
    const scene::Entity crate = s.create("Crate");
    s.world().get<scene::Transform>(crate)->position = {203, 2, 0};
    s.world().add<physics::ColliderComponent>(crate, physics::ColliderComponent{}); // Default layer
    s.world().add<physics::RigidBodyComponent>(crate, physics::RigidBodyComponent{});
    h.ed->select(ghost);
    h.frames(2); // the Inspector shows the layer by name
    h.ed->play();
    h.frames(150);
    scene::Scene& play = h.ed->active_scene();
    const scene::Entity pg = play.find_by_name("Ghost"), pc = play.find_by_name("Crate");
    REQUIRE_FALSE(pg.is_null());
    REQUIRE_FALSE(pc.is_null());
    CHECK(play.world().get<scene::Transform>(pg)->position.y < -1.0f); // passes through the floor
    CHECK(play.world().get<scene::Transform>(pc)->position.y > -0.2f); // lands on it
    h.ed->stop();
}

TEST_CASE("studio vehicle: Make Vehicle on a cube, undo removes the wheels, and the car simulates in play") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Cars", "Cars", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity car = h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE_FALSE(car.is_null());
    s.world().get<scene::Name>(car)->value = "Car";
    s.world().get<scene::Transform>(car)->position = {0, 3, 0};
    s.world().get<scene::Transform>(car)->scale = {1, 1, 1};
    physics::ColliderComponent col;
    col.size = {1.8f, 0.6f, 4.0f};
    s.world().add<physics::ColliderComponent>(car, col);
    physics::RigidBodyComponent rb;
    s.world().add<physics::RigidBodyComponent>(car, rb);
    h.ed->select(car);
    h.frames(2); // the "Drivable vehicle" card offers Make Vehicle
    const std::size_t undo_before = h.ed->undo_stack().size();
    CHECK(h.ed->make_vehicle(car) == 4);
    CHECK(h.ed->undo_stack().size() == undo_before + 1);
    CHECK(s.children(car).size() == 4);
    CHECK(s.world().get<physics::VehicleComponent>(car) != nullptr);
    h.frames(2); // the card shows the wheel count and the keyboard toggle
    CHECK(h.ed->set_vehicle_player_input(car, true));
    CHECK(s.world().get<physics::VehicleComponent>(car)->player_input);
    h.ed->undo();
    CHECK_FALSE(s.world().get<physics::VehicleComponent>(car)->player_input);
    h.ed->undo();
    CHECK(s.world().get<physics::VehicleComponent>(car) == nullptr);
    CHECK(s.children(car).empty());
    h.ed->redo();
    CHECK(s.children(car).size() == 4);
    REQUIRE(s.world().get<physics::VehicleComponent>(car) != nullptr);

    h.ed->play();
    h.frames(10);
    scene::Scene& ps = h.ed->active_scene();
    const scene::Entity pcar = ps.find_by_name("Car");
    REQUIRE_FALSE(pcar.is_null());
    REQUIRE(h.ed->play_physics() != nullptr);
    const physics::VehicleState st = h.ed->play_physics()->vehicle_state(pcar);
    CHECK_MESSAGE(st.valid, st.error);
    CHECK(st.wheels.size() == 4);
    h.ed->stop();
}

TEST_CASE("studio safe mode: unfinished openings switch it on, it skips project content and restarts normally") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init({}, false, [](editor::EditorOptions& o) { o.startup_frames = 4; }));
    ImGui::SetCurrentContext(h.ui->imgui());
    const sfs::path root = h.dir / "game";
    REQUIRE(h.ed->create_project(root, "Safe", "3d").ok());
    const std::string startup = h.ed->scene_path();
    CHECK_FALSE(startup.empty());
    CHECK_FALSE(h.ed->safe_mode());
    // The opening is recorded until startup_frames frames have run.
    CHECK(h.ed->startup_pending());
    CHECK(editor::unfinished_startups(root) == 1);
    h.frames(4);
    CHECK_FALSE(h.ed->startup_pending());
    CHECK_FALSE(sfs::exists(editor::startup_marker_path(root)));
    CHECK(editor::unfinished_startups(root) == 0);

    // Two openings that never finished (crashed, hung or killed) and an autosave they left behind.
    h.ed->close_project();
    REQUIRE(fs::write_text_atomic(editor::startup_marker_path(root), "{\"unfinished\": 2}").ok());
    const sfs::path autosave = root / ".gamut" / "autosave" / "untitled.vscene";
    sfs::create_directories(autosave.parent_path());
    REQUIRE(fs::write_text_atomic(autosave, R"({"format":"gamut.scene","version":1,"entities":[]})").ok());
    REQUIRE(h.ed->open_project(root).ok());
    CHECK(h.ed->safe_mode());
    CHECK(h.ed->safe_mode_reason().find("last 2 attempts") != std::string::npos);
    CHECK(editor::unfinished_startups(root) == 3); // this opening is recorded too
    CHECK(h.ed->scene_path().empty());            // the startup scene was not opened
    CHECK_FALSE(h.ed->recovery_available());      // autosaves are not offered...
    h.ed->play();
    CHECK(h.ed->play_state() == editor::PlayState::Editing); // play mode is off
    h.frames(2);
    CHECK(sfs::exists(autosave)); // ...and not deleted or overwritten
    CHECK(h.ed->safe_mode_card_visible());
    CHECK(ImGui::FindWindowByName("##safe_mode") != nullptr);
    CHECK(editor::safe_mode_skipped().size() == 6);
    // Opening a scene by hand works in safe mode.
    REQUIRE(h.ed->open_scene(startup).ok());
    CHECK_FALSE(h.ed->recovery_available());
    h.frames(2); // startup finished: the marker is gone, so the next start is normal
    CHECK(editor::unfinished_startups(root) == 0);

    // Restart Normally: everything is back on, including the startup scene.
    REQUIRE(h.ed->reopen_normally().ok());
    CHECK_FALSE(h.ed->safe_mode());
    CHECK(h.ed->scene_path() == startup);
    CHECK_FALSE(h.ed->safe_mode_card_visible());
    h.ed->play();
    CHECK(h.ed->play_state() == editor::PlayState::Playing);
    h.ed->stop();

    // Asking for it (launcher "Open in Safe Mode"); closing ends it.
    REQUIRE(h.ed->open_project_safe(root).ok());
    CHECK(h.ed->safe_mode());
    CHECK(h.ed->safe_mode_reason().find("you asked") != std::string::npos);
    h.ed->close_project();
    CHECK_FALSE(h.ed->safe_mode());
    CHECK_FALSE(sfs::exists(editor::startup_marker_path(root))); // closing is a finished start
    REQUIRE(h.ed->open_project(root).ok());
    CHECK_FALSE(h.ed->safe_mode());

    // A torn marker still counts as one unfinished opening; a missing project is not touched.
    h.ed->close_project();
    REQUIRE(fs::write_text_atomic(editor::startup_marker_path(root), "{").ok());
    CHECK(editor::unfinished_startups(root) == 1);
    CHECK(editor::unfinished_startups(h.dir / "missing") == 0);
    CHECK_FALSE(h.ed->open_project_safe(h.dir / "missing").ok());
    REQUIRE(h.ed->open_project(root).ok());
    CHECK_FALSE(h.ed->safe_mode()); // one unfinished opening is below the default of 2
}

TEST_CASE("studio safe mode: --safe-mode covers every project; safe_mode_after 0 never switches it on") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    {
        Studio h;
        REQUIRE(h.init({}, false, [](editor::EditorOptions& o) { o.safe_mode = true; }));
        const sfs::path root = h.dir / "game";
        REQUIRE(h.ed->create_project(root, "Forced", "2d").ok());
        CHECK(h.ed->safe_mode());
        CHECK(h.ed->safe_mode_reason().find("you asked") != std::string::npos);
        REQUIRE(h.ed->reopen_normally().ok());
        CHECK_FALSE(h.ed->safe_mode());
        h.ed.reset(); // a normal quit removes the record
        CHECK_FALSE(sfs::exists(editor::startup_marker_path(root)));
    }
    Studio h;
    REQUIRE(h.init({}, false, [](editor::EditorOptions& o) { o.safe_mode_after = 0; }));
    const sfs::path root = h.dir / "game";
    REQUIRE(project::Project::create(root, "Never", "3d").ok());
    REQUIRE(fs::write_text_atomic(editor::startup_marker_path(root), "{\"unfinished\": 9}").ok());
    REQUIRE(h.ed->open_project(root).ok());
    CHECK_FALSE(h.ed->safe_mode());
}

TEST_CASE("studio: the Script Debugger stops play mode at a breakpoint, inspects, steps and stops") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path root = h.dir / "Dbg";
    REQUIRE(h.ed->create_project(root, "Dbg", "3d").ok());
    h.frames(2);
    const std::string script = "scripts/crate.luau";
    // Line 14 is `self.speed = vector.magnitude(self.entity.velocity)` in Crate:update.
    REQUIRE(h.ed->toggle_breakpoint(script, 14));
    REQUIRE(h.ed->breakpoints().count(script) == 1);
    auto saved = fs::read_text(root / ".gamut" / "breakpoints.json");
    REQUIRE(saved);
    CHECK(saved->find("scripts/crate.luau") != std::string::npos);
    CHECK(h.ed->toggle_breakpoint(script, 99)); // a second line adds a breakpoint
    CHECK(h.ed->breakpoints().at(script).size() == 2);
    CHECK_FALSE(h.ed->toggle_breakpoint(script, 99)); // toggling again removes it
    CHECK(h.ed->breakpoints().at(script).size() == 1);

    struct Seen {
        script::StopReason reason;
        int line;
        std::string source, min_speed;
        bool has_self_local;
    };
    std::vector<Seen> seen;
    std::vector<script::StepAction> plan{script::StepAction::StepOver, script::StepAction::Continue};
    bool stop_game_on_next = false;
    int nested = 0;
    h.ed->set_frame_pump({.suspend = [] { ImGui::EndFrame(); },
                          .frame =
                              [&] {
                                  ++nested;
                                  h.frames(1); // a whole Studio frame while the script is stopped
                                  script::DebugStop* s = h.ed->debug_stop();
                                  REQUIRE(s != nullptr);
                                  REQUIRE_FALSE(s->frames().empty());
                                  Seen v{s->reason(), s->frames().front().line, s->frames().front().source, {}, false};
                                  if (auto r = s->evaluate("self.min_speed", 0)) v.min_speed = r->value;
                                  for (const auto& l : s->locals(0))
                                      v.has_self_local = v.has_self_local || l.name == "self";
                                  seen.push_back(v);
                                  if (stop_game_on_next) {
                                      h.ed->stop(); // deferred: the script finishes, then play stops
                                  } else {
                                      h.ed->debug_resume(plan.empty() ? script::StepAction::Continue : plan.front());
                                      if (!plan.empty()) plan.erase(plan.begin());
                                  }
                                  return true;
                              },
                          .resume = [&] { h.ui->new_frame(1.0f / 60.0f, {static_cast<float>(Studio::W), static_cast<float>(Studio::H)}); }});
    h.ed->play();
    REQUIRE(h.ed->play_state() == editor::PlayState::Playing);
    h.frames(1);
    REQUIRE(seen.size() >= 2);
    CHECK(seen[0].reason == script::StopReason::Breakpoint);
    CHECK(seen[0].line == 14);
    CHECK(seen[0].source == script);
    CHECK(seen[0].min_speed == "1.5");
    CHECK(seen[0].has_self_local);
    CHECK(seen[1].reason == script::StopReason::Step);
    CHECK(seen[1].line > 14);
    CHECK(h.ed->debug_stops() == seen.size());
    CHECK_FALSE(h.ed->debug_stopped());
    CHECK(nested == static_cast<int>(seen.size()));
    // The source view follows the stop and the breakpoint verifies in the running game.
    const auto states = h.ed->breakpoint_states(script);
    REQUIRE(states.size() == 1);
    CHECK(states[0].verified);
    CHECK(states[0].line == 14);

    // Stop while stopped: the call finishes without stopping again and play mode ends.
    stop_game_on_next = true;
    const std::size_t before = seen.size();
    h.frames(1);
    CHECK(seen.size() == before + 1);
    CHECK(h.ed->play_state() == editor::PlayState::Editing);
    CHECK_FALSE(h.ed->debug_stopped());

    // Breakpoints and the break-on-error choice persist with the project.
    h.ed->set_break_on_error(false);
    h.ed->set_frame_pump({});
    REQUIRE(h.ed->open_project(root).ok());
    CHECK(h.ed->breakpoints().count(script) == 1);
    CHECK_FALSE(h.ed->break_on_error());
    // Without a frame pump (headless) a breakpoint is counted but never blocks.
    h.ed->play();
    h.frames(2);
    CHECK(h.ed->debug_stops() > 0);
    CHECK(h.ed->play_state() == editor::PlayState::Playing);
    h.ed->stop();
}

TEST_CASE("studio: graph functions, comment frames and node breakpoints with pin values while paused") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path root = h.dir / "GraphDbg";
    REQUIRE(h.ed->create_project(root, "GraphDbg", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto id = ed.create_graph("scripts/Adder.vgraph");
    REQUIRE(id.ok());
    REQUIRE(ed.open_graph_editor(*id).ok());
    const std::uint32_t start = 1, log = 2; // the starter graph: On Start -> Log

    // A function add_one(arg) -> result built from the side panel's edit API.
    CHECK_FALSE(ed.graph_add_function("not valid"));
    REQUIRE(ed.graph_add_function("add_one", 0, 300));
    CHECK_FALSE(ed.graph_add_function("add_one")); // duplicate
    const std::uint32_t entry = ed.editing_graph().nodes.back().id;
    CHECK(ed.editing_graph().node(entry)->type == "function.entry");
    graph::GraphFunction fn = *ed.editing_graph().function("add_one");
    fn.inputs.push_back({"arg", graph::PinType::Number, json::Value(0.0)});
    fn.outputs.push_back({"result", graph::PinType::Number, json::Value(0.0)});
    REQUIRE(ed.graph_update_function("add_one", fn));
    const auto add = ed.graph_add_node("math.add", 260, 300);
    const auto ret = ed.graph_add_node("function.return", 520, 300);
    REQUIRE(ed.graph_set_config(ret, "function", json::Value("add_one")));
    REQUIRE(ed.graph_connect(entry, "out", ret, "in"));
    REQUIRE(ed.graph_connect(entry, "arg", add, "a"));
    REQUIRE(ed.graph_set_literal(add, "b", json::Value(1.0)));
    REQUIRE(ed.graph_connect(add, "result", ret, "result"));
    // On Start -> Call add_one(41) -> Log(result).
    const auto call = ed.graph_add_node("function.call", 260, 0);
    REQUIRE(ed.graph_set_config(call, "function", json::Value("add_one")));
    REQUIRE(ed.graph_set_literal(call, "arg", json::Value(41.0)));
    REQUIRE(ed.graph_connect(start, "out", call, "in"));
    REQUIRE(ed.graph_connect(call, "out", log, "in"));
    REQUIRE(ed.graph_connect(call, "result", log, "message"));
    REQUIRE(ed.graph_add_variable({"count", graph::PinType::Number, json::Value(7.0), true}));
    CHECK(ed.graph_diagnostics().empty());
    h.frames(2); // the side panel lists the function and its parameters

    // Renaming retargets the Entry, Return and Call nodes; undo restores the old name.
    fn = *ed.editing_graph().function("add_one");
    fn.name = "increment";
    REQUIRE(ed.graph_update_function("add_one", fn));
    CHECK(ed.editing_graph().node(call)->config["function"].as_string_or("") == "increment");
    CHECK(ed.editing_graph().node(entry)->config["function"].as_string_or("") == "increment");
    CHECK(ed.graph_diagnostics().empty());
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().node(call)->config["function"].as_string_or("") == "add_one");
    // Removing an input drops the links to its pins (they no longer exist); undo brings them back.
    const std::size_t links = ed.editing_graph().links.size();
    fn = *ed.editing_graph().function("add_one");
    fn.inputs.clear();
    REQUIRE(ed.graph_update_function("add_one", fn));
    CHECK(ed.editing_graph().links.size() == links - 1); // entry.arg -> add.a
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().links.size() == links);
    // Function-local variables: Get/Set nodes follow a rename; undo restores it.
    fn = *ed.editing_graph().function("add_one");
    fn.locals.push_back({"tmp", graph::PinType::Number, json::Value(0.0), false});
    REQUIRE(ed.graph_update_function("add_one", fn));
    const auto local_get = ed.graph_add_node("variable.get", 260, 380);
    REQUIRE(ed.graph_set_config(local_get, "variable", json::Value("tmp")));
    CHECK(ed.editing_graph().output_pins(*ed.editing_graph().node(local_get)).back().type == graph::PinType::Number);
    fn.locals[0].name = "scratch";
    REQUIRE(ed.graph_update_function("add_one", fn));
    CHECK(ed.editing_graph().node(local_get)->config["variable"].as_string_or("") == "scratch");
    REQUIRE(ed.graph_remove_node(local_get));
    fn.locals.clear();
    REQUIRE(ed.graph_update_function("add_one", fn));
    CHECK(ed.graph_diagnostics().empty());

    // Removing the function leaves errors on the nodes that use it.
    REQUIRE(ed.graph_remove_function("add_one"));
    CHECK_FALSE(ed.graph_diagnostics().empty());
    REQUIRE(ed.graph_undo());
    CHECK(ed.graph_diagnostics().empty());

    // Comment frames: around nodes, edited and removed with undo; they never change the script.
    CHECK(ed.graph_add_comment_around({}) == 0);
    CHECK(ed.graph_add_comment("tiny", 0, 0, 10, 10) == 0);
    const auto frame = ed.graph_add_comment_around({entry, add, ret}, "add_one body");
    REQUIRE(frame != 0);
    graph::GraphComment c = ed.editing_graph().comments.back();
    CHECK(c.x < 0.0f);
    CHECK(c.y < 300.0f);
    CHECK(c.x + c.width > 520.0f + 190.0f);
    c.text = "Adds one";
    c.color[0] = 0.8f;
    REQUIRE(ed.graph_update_comment(frame, c));
    CHECK(ed.editing_graph().comments.back().text == "Adds one");
    const auto scratch = ed.graph_add_comment("scratch", 900, 900, 200, 100);
    REQUIRE(ed.graph_remove_comment(scratch));
    CHECK(ed.editing_graph().comments.size() == 1);
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().comments.size() == 2);
    REQUIRE(ed.graph_remove_comment(scratch));
    CHECK_FALSE(ed.graph_remove_comment(scratch));
    h.frames(2); // frames draw behind the nodes

    // A breakpoint on the Log node is saved in the graph (format version 2).
    CHECK(ed.graph_toggle_breakpoint(log));
    CHECK(ed.editing_graph().node(log)->breakpoint);
    CHECK_FALSE(ed.graph_toggle_breakpoint(999));
    REQUIRE(ed.save_graph().ok());
    auto text = fs::read_text(root / "assets" / "scripts" / "Adder.vgraph");
    REQUIRE(text);
    CHECK(text->find("\"version\": 2") != std::string::npos);
    CHECK(text->find("\"breakpoint\": true") != std::string::npos);

    const scene::Entity e = ed.create_entity(editor::Primitive::Cube);
    ed.select(e);
    REQUIRE(ed.assign_graph_to(e));

    struct Seen {
        std::uint32_t paused{0};
        std::string result, count, source;
    };
    std::vector<Seen> seen;
    h.ed->set_frame_pump({.suspend = [] { ImGui::EndFrame(); },
                          .frame =
                              [&] {
                                  h.frames(1); // the Graph Editor draws the paused node and pin values
                                  Seen v;
                                  v.paused = h.ed->graph_paused_node();
                                  if (script::DebugStop* st = h.ed->debug_stop(); st && !st->frames().empty())
                                      v.source = st->frames().front().source;
                                  for (const auto& w : h.ed->graph_watches()) {
                                      if (w.node == call && w.pin == "result") v.result = w.value;
                                      if (w.node == 0 && w.pin == "count") v.count = w.value;
                                  }
                                  seen.push_back(v);
                                  h.ed->debug_resume(script::StepAction::Continue);
                                  return true;
                              },
                          .resume = [&] { h.ui->new_frame(1.0f / 60.0f, {static_cast<float>(Studio::W), static_cast<float>(Studio::H)}); }});
    h.ed->play();
    REQUIRE(h.ed->play_state() == editor::PlayState::Playing);
    h.frames(2);
    REQUIRE(seen.size() == 1); // On Start runs once
    CHECK(seen[0].source == "scripts/Adder.vgraph");
    CHECK(seen[0].paused == log);
    CHECK(seen[0].result == "42");
    CHECK(seen[0].count == "7");
    CHECK_FALSE(h.ed->debug_stopped());
    CHECK(h.ed->graph_paused_node() == 0);
    CHECK(h.ed->graph_watches().empty());
    h.ed->stop();

    // Clearing the breakpoint (no play session) and playing again runs without stopping.
    CHECK_FALSE(ed.graph_toggle_breakpoint(log));
    REQUIRE(ed.save_graph().ok());
    h.ed->play();
    h.frames(2);
    CHECK(seen.size() == 1);
    h.ed->stop();
    h.ed->set_frame_pump({});
}

TEST_CASE("studio workspace: open panels and the layout preset are remembered between sessions") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Remember", "Remember", "2d").ok());
    h.frames(2);
    h.ed->apply_layout(editor::Layout::Animation);
    h.frames(1);
    h.ed->set_panel_open(editor::Panel::Console, false);
    h.ed->set_panel_open(editor::Panel::Profiler, true);
    h.frames(2);
    const auto prefs = h.ed->preferences_file();
    {
        auto text = fs::read_text(prefs);
        REQUIRE(text);
        auto doc = json::parse(text.value());
        REQUIRE(doc);
        CHECK(doc.value()["workspace"]["layout"].as_string_or("") == "Animation");
    }

    // A second session reading the same preferences restores both.
    editor::EditorOptions o;
    o.recent_file = h.dir / "recent.json";
    o.default_project_dir = h.dir;
    o.diagnostics_dir = h.dir / "diagnostics";
    h.ed.reset();
    auto e = editor::Editor::create(*gpu().ctx, *h.ui, nullptr, nullptr, o);
    REQUIRE(e);
    h.ed = std::move(e).value();
    h.ed->set_viewport_size_override(320, 180);
    CHECK(h.ed->layout() == editor::Layout::Animation);
    CHECK_FALSE(h.ed->panel_open(editor::Panel::Console));
    CHECK(h.ed->panel_open(editor::Panel::Profiler));
    CHECK(h.ed->panel_open(editor::Panel::Sequencer));
    CHECK(h.ed->panel_open(editor::Panel::Viewport));
    REQUIRE(h.ed->open_project(h.dir / "Remember").ok());
    h.frames(2);
    CHECK_FALSE(h.ed->panel_open(editor::Panel::Console));
    CHECK(h.ed->panel_open(editor::Panel::Profiler));
}

TEST_CASE("studio workspace: named layouts keep panels and docking and survive restarts") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Named", "Named", "2d").ok());
    h.frames(2);
    h.ed->apply_layout(editor::Layout::Debugging);
    h.frames(3);
    CHECK_FALSE(h.ed->save_custom_layout("   ")); // needs a name
    REQUIRE(h.ed->save_custom_layout(" Bug Hunt "));
    REQUIRE(h.ed->custom_layouts().size() == 1);
    CHECK(h.ed->custom_layouts()[0].name == "Bug Hunt");
    CHECK(h.ed->custom_layouts()[0].ini.find("[Docking]") != std::string::npos);
    h.ed->apply_layout(editor::Layout::Default);
    h.frames(2);
    CHECK_FALSE(h.ed->panel_open(editor::Panel::Profiler));
    REQUIRE(h.ed->apply_custom_layout("Bug Hunt"));
    h.frames(3); // docking is restored at the start of the next frame
    CHECK(h.ed->panel_open(editor::Panel::Profiler));
    CHECK(h.ed->panel_open(editor::Panel::Network));
    CHECK_FALSE(h.ed->apply_custom_layout("Missing"));
    REQUIRE(h.ed->save_custom_layout("Bug Hunt")); // same name replaces
    CHECK(h.ed->custom_layouts().size() == 1);

    editor::EditorOptions o;
    o.recent_file = h.dir / "recent.json";
    o.default_project_dir = h.dir;
    o.diagnostics_dir = h.dir / "diagnostics";
    h.ed.reset();
    auto e = editor::Editor::create(*gpu().ctx, *h.ui, nullptr, nullptr, o);
    REQUIRE(e);
    h.ed = std::move(e).value();
    h.ed->set_viewport_size_override(320, 180);
    REQUIRE(h.ed->custom_layouts().size() == 1);
    CHECK(((h.ed->custom_layouts()[0].panels >> static_cast<int>(editor::Panel::Profiler)) & 1u) == 1u);
    CHECK(h.ed->delete_custom_layout("Bug Hunt"));
    CHECK(h.ed->custom_layouts().empty());
}

TEST_CASE("studio behaviour guides: patrol and platform routes, chase ranges and jump arcs show for the selection") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Guides", "Guides", "2d").ok());
    h.frames(2);
    auto& w = h.ed->edit_scene().world();
    const scene::Entity lift = h.ed->create_entity(editor::Primitive::Sprite);
    w.get<scene::Transform>(lift)->position = {1, 2, 0};
    w.add<script::MovingPlatformComponent>(lift).offset = {4, 0, 0};
    const auto lines = h.ed->behaviour_guides(lift, true);
    REQUIRE(lines.size() >= 3);
    CHECK(lines[0].a.x == doctest::Approx(1));
    CHECK(lines[0].b.x == doctest::Approx(5)); // the route
    CHECK(lines[0].b.y == doctest::Approx(2));
    const scene::Entity chaser = h.ed->create_entity(editor::Primitive::Sprite);
    w.add<script::ChaseComponent>(chaser);
    CHECK(h.ed->behaviour_guides(chaser, true).size() == 96); // detect and lose circles
    const scene::Entity pad = h.ed->create_entity(editor::Primitive::Sprite);
    w.add<script::JumpPadComponent>(pad).strength = 9.81f;
    const auto arc = h.ed->behaviour_guides(pad, true);
    REQUIRE(arc.size() == 34); // 32 arc segments and the peak cross
    CHECK(arc[15].b.y - arc[0].a.y == doctest::Approx(4.905f).epsilon(0.01)); // v^2 / 2g with g = 9.81
    CHECK(arc[31].b.y == doctest::Approx(arc[0].a.y).epsilon(0.01));
    const scene::Entity plain = h.ed->create_entity(editor::Primitive::Sprite);
    CHECK(h.ed->behaviour_guides(plain, true).empty());
    h.ed->select(lift);
    h.frames(2); // drawn without errors
}

TEST_CASE("studio inspector: inventories, timers and attributes are shown and items can be added") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Inv", "Inv", "2d").ok());
    h.frames(2);
    auto& w = h.ed->edit_scene().world();
    const scene::Entity e = h.ed->create_entity(editor::Primitive::Sprite);
    bool listed = false;
    for (const auto& c : h.ed->component_choices(e))
        if (c.id == "Inventory") listed = true;
    CHECK(listed);
    REQUIRE(h.ed->add_component(e, "Inventory"));
    CHECK_FALSE(h.ed->add_component(e, "Inventory")); // only once
    REQUIRE(w.get<gameplay::InventoryComponent>(e));
    CHECK(gameplay::add_item(h.ed->edit_scene(), e, "Key", 2) == 2);
    gameplay::start_timer(h.ed->edit_scene(), e, "tick", 3, true);
    h.ed->select(e);
    h.frames(3); // all three sections draw
    CHECK(w.get<gameplay::TimersComponent>(e));
    CHECK(gameplay::item_count(h.ed->edit_scene(), e, "Key") == 2);

    // Paused timers, stacked and tag-only effects draw with their buttons (ADR-1309).
    REQUIRE(gameplay::pause_timer(h.ed->edit_scene(), e, "tick", true));
    w.add<gameplay::AttributeSetComponent>(e, gameplay::AttributeSetComponent{"health = 100 [0..100]"});
    auto& at = w.add<gameplay::AttributesComponent>(e);
    auto parsed = gameplay::parse_attributes("health = 100 [0..100]");
    REQUIRE(parsed);
    at.attributes = *parsed;
    gameplay::EffectSpec poison{.name = "poison", .attribute = "health", .magnitude = -1, .duration = 5, .period = 1,
                                .stacking = gameplay::Stacking::Stack, .max_stacks = 3};
    const auto id = gameplay::apply_effect(h.ed->edit_scene(), e, poison);
    (void)gameplay::apply_effect(h.ed->edit_scene(), e, poison);
    (void)gameplay::apply_effect(h.ed->edit_scene(), e, gameplay::EffectSpec{.name = "stunned", .duration = -1, .grant_tag = "stunned"});
    h.frames(3);
    REQUIRE(w.get<gameplay::AttributesComponent>(e));
    CHECK(w.get<gameplay::AttributesComponent>(e)->effects.size() == 2); // poison stacked
    CHECK(gameplay::remove_effect(h.ed->edit_scene(), e, id));
    CHECK(gameplay::stop_timer(h.ed->edit_scene(), e, "tick"));
    h.frames(2);
}

TEST_CASE("studio bake lighting: Assets > Bake Lighting bakes off the UI thread and is one undo step") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    CHECK_FALSE(h.ed->start_lighting_bake().ok()); // no project
    REQUIRE(h.ed->create_project(h.dir / "Lit", "Lit", "3d").ok());
    REQUIRE_FALSE(h.ed->scene_path().empty());

    // New 3D projects ship with their lighting already baked (ADR-0134).
    scene::Scene& s = h.ed->edit_scene();
    std::string shipped;
    s.world().each<gameplay::EnvironmentComponent>([&](const gameplay::EnvironmentComponent& e) { shipped = e.lightmap; });
    CHECK(shipped == runtime::default_lightmap_path(h.ed->scene_path()));
    CHECK(sfs::exists(h.dir / "Lit" / shipped));

    // Strip it back to realtime-only: nothing marked Static Lighting is refused with a hint.
    s.world().each<scene::MeshRendererComponent>([](scene::MeshRendererComponent& mr) { mr.lightmapped = false; });
    s.world().each<gameplay::EnvironmentComponent>([](gameplay::EnvironmentComponent& e) { e.lightmap.clear(); });
    const Status none = h.ed->start_lighting_bake();
    REQUIRE_FALSE(none.ok());
    CHECK_FALSE(h.ed->baking_lighting());

    int marked = 0;
    s.world().each<scene::MeshRendererComponent>([&](scene::MeshRendererComponent& mr) {
        if (marked < 2 && !mr.primitive.empty()) {
            mr.lightmapped = true;
            ++marked;
        }
    });
    REQUIRE(marked > 0);

    render::LightmapSettings fast;
    fast.samples = 8;
    fast.bounces = 1;
    fast.texels_per_unit = 2;
    fast.max_atlas_size = 256;
    REQUIRE(h.ed->start_lighting_bake(fast).ok());
    CHECK(h.ed->baking_lighting());
    CHECK_FALSE(h.ed->start_lighting_bake(fast).ok()); // one at a time
    h.frames(1);                                        // the editor keeps drawing meanwhile
    h.ed->wait_for_lighting_bake();
    CHECK_FALSE(h.ed->baking_lighting());
    REQUIRE_MESSAGE(h.ed->last_lighting_bake().has_value(), h.ed->lighting_bake_error());
    CHECK(h.ed->last_lighting_bake()->receivers == static_cast<std::uint32_t>(marked));

    const std::string expected = runtime::default_lightmap_path(h.ed->scene_path());
    CHECK(sfs::exists(h.dir / "Lit" / expected));
    std::string env_path;
    s.world().each<gameplay::EnvironmentComponent>([&](const gameplay::EnvironmentComponent& e) { env_path = e.lightmap; });
    CHECK(env_path == expected);
    h.frames(2); // renders with the lightmap

    // Cancelling a bake (ADR-1217) drops it: the lightmap on disk is not rewritten.
    const auto written = sfs::last_write_time(h.dir / "Lit" / expected);
    REQUIRE(h.ed->start_lighting_bake(fast).ok());
    CHECK(h.ed->cancel_background_task(editor::Editor::BackgroundTaskKind::LightingBake).ok());
    CHECK_FALSE(h.ed->baking_lighting());
    CHECK_FALSE(h.ed->cancel_background_task(editor::Editor::BackgroundTaskKind::LightingBake).ok());
    h.frames(2);
    CHECK(sfs::last_write_time(h.dir / "Lit" / expected) == written);

    // Undo takes the scene back to realtime-only lighting (the file stays on disk).
    h.ed->undo();
    env_path.clear();
    h.ed->edit_scene().world().each<gameplay::EnvironmentComponent>(
        [&](const gameplay::EnvironmentComponent& e) { env_path = e.lightmap; });
    CHECK(env_path.empty());
}

TEST_CASE("studio asset references: find users, rename keeps the scene working, delete warns first") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Ref Game", "Ref Game", "3d").ok());
    const sfs::path root = h.ed->project()->root();
    sfs::create_directories(root / "assets" / "scripts");
    std::ofstream(root / "assets" / "scripts" / "mover.luau") << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    const auto* rec = h.ed->assets()->find_path("scripts/mover.luau");
    REQUIRE(rec);
    const Uuid script = rec->uuid;
    CHECK(h.ed->asset_users(script).empty());

    // An entity uses the script by path; the saved scene is now a user.
    const auto e = h.ed->create_entity(editor::Primitive::Empty);
    auto& w = h.ed->active_scene().world();
    w.add<script::ScriptComponent>(e);
    w.get<script::ScriptComponent>(e)->script = "scripts/mover.luau";
    const Uuid entity = h.ed->active_scene().uuid(e);
    REQUIRE(h.ed->save_scene().ok());
    const auto users = h.ed->asset_users(script);
    REQUIRE(users.size() == 1);
    CHECK(users[0].file == h.ed->scene_path());
    CHECK(users[0].by_path);

    // The References window, Rename dialog and Delete confirmation all draw.
    h.ed->open_asset_references(script);
    CHECK(h.ed->asset_references_open());
    h.frames(2);
    h.ed->begin_rename_asset(script);
    h.frames(2);

    // Rename moves the file, keeps the ID and rewrites the scene, which is reloaded.
    auto r = h.ed->rename_asset(script, "scripts/movement/mover_v2.luau");
    REQUIRE_MESSAGE(r.ok(), r.error().message);
    CHECK(r->rewritten == std::vector<std::string>{h.ed->scene_path()});
    CHECK(sfs::exists(root / "assets" / "scripts" / "movement" / "mover_v2.luau"));
    REQUIRE(h.ed->assets()->find(script));
    CHECK(h.ed->assets()->find(script)->path == "scripts/movement/mover_v2.luau");
    const auto again = h.ed->active_scene().find(entity);
    REQUIRE_FALSE(again.is_null());
    REQUIRE(h.ed->active_scene().world().get<script::ScriptComponent>(again));
    CHECK(h.ed->active_scene().world().get<script::ScriptComponent>(again)->script == "scripts/movement/mover_v2.luau");
    CHECK_FALSE(h.ed->dirty());
    CHECK_FALSE(h.ed->rename_asset(script, "../outside.luau").ok());
    h.frames(2);

    h.ed->begin_delete_asset(script);
    h.frames(2);
    REQUIRE(h.ed->delete_asset(script).ok());
    CHECK(h.ed->assets()->find(script) == nullptr);
    CHECK_FALSE(sfs::exists(root / "assets" / "scripts" / "movement" / "mover_v2.luau"));
    h.frames(2); // dialogs close themselves when their asset is gone
    CHECK_FALSE(h.ed->asset_references_open());

    // Delete moved it to the Trash; Restore brings it back with the same ID (ADR-0177).
    const auto trash = h.ed->trash_entries();
    REQUIRE(trash.size() == 1);
    CHECK(trash[0].original_path == "scripts/movement/mover_v2.luau");
    CHECK(trash[0].uuid == script);
    h.ed->open_trash();
    h.frames(2);
    CHECK(h.ed->trash_open());
    REQUIRE(h.ed->restore_trashed(trash[0].id).ok());
    REQUIRE(h.ed->assets()->find(script));
    CHECK(h.ed->assets()->find(script)->path == "scripts/movement/mover_v2.luau");
    CHECK(h.ed->focused_asset() == script);
    CHECK(h.ed->asset_users(script).size() == 1);
    CHECK(h.ed->trash_entries().empty());
    h.frames(2); // the empty Trash draws

    // Folders: rename the whole folder (scene rewritten and reloaded), then drag-move one asset.
    h.ed->set_asset_folder("scripts/movement");
    h.ed->begin_rename_folder("scripts");
    h.frames(2); // the Rename Folder dialog draws
    auto fr = h.ed->rename_asset_folder("scripts", "logic");
    REQUIRE_MESSAGE(fr.ok(), fr.error().message);
    // The scene names our script; the template's crate prefab names its own scripts by path.
    CHECK(std::ranges::find(fr->rewritten, h.ed->scene_path()) != fr->rewritten.end());
    CHECK(h.ed->asset_folder() == "logic/movement");
    CHECK(h.ed->assets()->find(script)->path == "logic/movement/mover_v2.luau");
    {
        const auto moved = h.ed->active_scene().find(entity);
        REQUIRE_FALSE(moved.is_null());
        CHECK(h.ed->active_scene().world().get<script::ScriptComponent>(moved)->script == "logic/movement/mover_v2.luau");
    }
    CHECK_FALSE(h.ed->rename_asset_folder("logic", "logic/inner").ok());
    REQUIRE(h.ed->move_asset_to_folder(script, "").ok()); // to the assets root
    CHECK(h.ed->assets()->find(script)->path == "mover_v2.luau");
    CHECK(h.ed->move_asset_to_folder(script, "").ok());   // already there: nothing to do
    CHECK(h.ed->asset_users(script).size() == 1);
    h.frames(2);
    REQUIRE(h.ed->delete_asset(script).ok());
    REQUIRE(h.ed->purge_trashed().ok());
    CHECK(h.ed->trash_entries().empty());
    CHECK(h.ed->focused_asset().is_nil());
}

TEST_CASE("behaviour tree document: structural edits keep pre-order, undo restores, save reloads the same tree") {
    using ai::NodeType;
    editor::BehaviorTreeDocument doc;
    REQUIRE(doc.nodes().size() == 2);
    CHECK(doc.nodes()[0].type == NodeType::Selector);
    CHECK(doc.validate().empty());
    CHECK_FALSE(doc.dirty());

    // Add a Sequence under the root, a Check and a Move To under it.
    auto seq = doc.add_child(0, NodeType::Sequence);
    REQUIRE(seq.ok());
    CHECK(doc.nodes()[static_cast<std::size_t>(*seq)].type == NodeType::Sequence);
    CHECK(doc.node_problem(*seq) == "needs at least one child");
    CHECK_FALSE(doc.validate().empty());
    auto check = doc.add_child(*seq, NodeType::Check);
    REQUIRE(check.ok());
    auto mv = doc.add_child(*seq, NodeType::MoveTo);
    REQUIRE(mv.ok());
    CHECK(doc.validate().empty());
    CHECK(doc.dirty());
    // Pre-order: root, wait, sequence, check, move_to.
    REQUIRE(doc.nodes().size() == 5);
    CHECK(doc.nodes()[1].type == NodeType::Wait);
    CHECK(doc.nodes()[2].type == NodeType::Sequence);
    CHECK(doc.nodes()[3].type == NodeType::Check);
    CHECK(doc.nodes()[4].type == NodeType::MoveTo);
    CHECK(doc.nodes()[4].depth == 2);
    CHECK(doc.parent_of(4) == 2);

    // Leaves take no children; decorators only one.
    CHECK_FALSE(doc.add_child(1, NodeType::Wait).ok());
    CHECK_FALSE(doc.can_add_child(3));

    // Move the sequence before the wait: the selector tries it first.
    auto moved = doc.move(2, -1);
    REQUIRE(moved.ok());
    CHECK(*moved == 1);
    CHECK(doc.nodes()[1].type == NodeType::Sequence);
    CHECK(doc.nodes()[4].type == NodeType::Wait);
    CHECK_FALSE(doc.move(1, -1).ok());

    // Wrap the Move To in a Timeout, then turn the Check into a Guard? No: a Check keeps its
    // condition when it becomes a Guard, but a Guard needs a child, so change the Wait instead.
    auto wrapped = doc.wrap(3, NodeType::Timeout);
    REQUIRE(wrapped.ok());
    CHECK(doc.nodes()[static_cast<std::size_t>(*wrapped)].type == NodeType::Timeout);
    CHECK(doc.nodes()[static_cast<std::size_t>(*wrapped) + 1].type == NodeType::MoveTo);
    CHECK(doc.validate().empty());
    CHECK_FALSE(doc.change_type(1, NodeType::Log).ok()); // a sequence with children cannot become a leaf
    auto changed = doc.change_type(static_cast<int>(doc.nodes().size()) - 1, NodeType::Log);
    REQUIRE(changed.ok());
    CHECK(doc.nodes().back().type == NodeType::Log);
    CHECK_FALSE(doc.nodes().back().action.empty());

    // Wrapping the root makes the decorator the new root.
    auto top = doc.wrap(0, NodeType::Repeat);
    REQUIRE(top.ok());
    CHECK(*top == 0);
    CHECK(doc.nodes()[0].type == NodeType::Repeat);
    CHECK(doc.nodes()[1].type == NodeType::Selector);
    CHECK(doc.nodes()[1].depth == 1);

    // Duplicate and delete subtrees; the root cannot be deleted.
    const std::size_t before = doc.nodes().size();
    auto dup = doc.duplicate(2); // the sequence and its 3 descendants
    REQUIRE(dup.ok());
    CHECK(doc.nodes().size() == before + 4);
    auto removed = doc.remove(*dup);
    REQUIRE(removed.ok());
    CHECK(doc.nodes().size() == before);
    CHECK_FALSE(doc.remove(0).ok());

    // Property edits are one undo step each.
    doc.begin_edit("Edit Check");
    doc.mutable_node(3).key = "enemy";
    doc.mutable_node(3).op = ai::CompareOp::Greater;
    doc.mutable_node(3).value = 2.0;
    doc.end_edit();
    CHECK(editor::bt_node_summary(doc.nodes()[3]) == "enemy > 2");
    doc.begin_edit("Clear key");
    doc.mutable_node(3).key.clear();
    doc.end_edit();
    CHECK(doc.node_problem(3) == "needs a blackboard key");
    REQUIRE(doc.undo());
    CHECK(doc.nodes()[3].key == "enemy");
    REQUIRE(doc.redo());
    CHECK(doc.nodes()[3].key.empty());
    REQUIRE(doc.undo());
    doc.begin_edit("Add default"); // a new edit drops the redo of "Clear key"
    CHECK_FALSE(doc.can_redo());
    doc.mutable_defaults().set("enemy", 0.0);
    doc.end_edit();

    // Undo walks every structural step back to the starter tree.
    int steps = 0;
    while (doc.undo()) ++steps;
    CHECK(steps >= 10);
    CHECK(doc.nodes().size() == 2);
    while (doc.redo()) {
    }
    CHECK(doc.nodes()[0].type == NodeType::Repeat);

    // Save, load back and compare through the runtime parser.
    const sfs::path file = sfs::temp_directory_path() / ("gamut_bt_" + Uuid::generate().to_string().substr(0, 8) + ".vbt");
    REQUIRE(doc.save_as(file, "ai/test.vbt").ok());
    CHECK_FALSE(doc.dirty());
    auto loaded = editor::BehaviorTreeDocument::load(file, "ai/test.vbt");
    REQUIRE(loaded.ok());
    REQUIRE(loaded->nodes().size() == doc.nodes().size());
    for (std::size_t i = 0; i < doc.nodes().size(); ++i) {
        CAPTURE(i);
        CHECK(loaded->nodes()[i].type == doc.nodes()[i].type);
        CHECK(loaded->nodes()[i].children == doc.nodes()[i].children);
        CHECK(loaded->nodes()[i].key == doc.nodes()[i].key);
    }
    CHECK(loaded->defaults().has("enemy"));
    // Invalid files are refused with the parser's reason.
    std::ofstream(file) << R"({"root": {"type": "sequence"}})";
    auto bad = editor::BehaviorTreeDocument::load(file, "ai/test.vbt");
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("needs children") != std::string::npos);
    sfs::remove(file);

    // Every catalogued type has a label, a category and a fresh node that is valid on its own
    // (leaves) or with one child (decorators/composites).
    for (const auto& info : editor::bt_node_catalog()) {
        CAPTURE(info.label);
        CHECK(std::string_view(info.description).size() > 10);
        editor::BehaviorTreeDocument d;
        auto added = d.add_child(0, info.type);
        REQUIRE(added.ok());
        if (ai::node_arity(info.type) != ai::NodeArity::Leaf) REQUIRE(d.add_child(*added, NodeType::Succeed).ok());
        CHECK(d.validate().empty());
    }
    // The query node defaults to a cover search and summarises its tests.
    const ai::Node q = editor::bt_default_node(NodeType::Query);
    CHECK(q.key == "cover");
    CHECK(editor::bt_node_summary(q) == "cover = ring 8 m around self, hidden from target, distance to target, near self");
}

TEST_CASE("studio behaviour tree editor: open from Assets, edit, save, and live statuses during Play") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "BT Game", "BT Game", "3d").ok());
    h.frames(2);
    CHECK(h.ed->behavior_tree_document() == nullptr);
    h.ed->show_panel(editor::Panel::BehaviorTreeEditor);
    h.frames(2); // the empty state draws

    auto id = h.ed->create_behavior_tree("ai/guard");
    REQUIRE(id.ok());
    const auto* rec = h.ed->assets()->find(*id);
    REQUIRE(rec);
    CHECK(rec->path == "ai/guard.vbt");
    CHECK_FALSE(h.ed->create_behavior_tree("ai/guard").ok()); // already exists
    // Inspector "New Tree" names the file after the object; taken names are numbered.
    CHECK(h.ed->suggested_behavior_tree_path("Guard 1 (blue)") == "ai/Guard1blue.vbt");
    CHECK(h.ed->suggested_behavior_tree_path("guard") == "ai/guard_2.vbt");
    CHECK(h.ed->suggested_behavior_tree_path("../..") == "");
    auto* doc = h.ed->behavior_tree_document();
    REQUIRE(doc);
    CHECK(doc->asset_path() == "ai/guard.vbt");
    h.frames(3);
    CHECK(ImGui::FindWindowByName("###BehaviourTree") != nullptr);

    // Build: selector { sequence { set done=true }, wait }.
    auto seq = doc->add_child(0, ai::NodeType::Sequence);
    REQUIRE(seq.ok());
    auto set = doc->add_child(*seq, ai::NodeType::Set);
    REQUIRE(set.ok());
    doc->begin_edit("key");
    doc->mutable_node(*set).key = "done";
    doc->end_edit();
    REQUIRE(doc->move(*seq, -1).ok());
    h.ed->select_behavior_tree_node(1);
    h.frames(3); // canvas, palette and details for a selected composite
    CHECK(doc->dirty());
    REQUIRE(h.ed->save_behavior_tree().ok());
    CHECK_FALSE(doc->dirty());
    auto text = fs::read_text(h.ed->assets()->source_path(*rec));
    REQUIRE(text.ok());
    CHECK(text->find("\"done\"") != std::string::npos);

    // Reopening from the asset gives the same tree.
    REQUIRE(h.ed->open_behavior_tree(*id).ok());
    doc = h.ed->behavior_tree_document();
    REQUIRE(doc->nodes().size() == 4);
    CHECK(doc->nodes()[1].type == ai::NodeType::Sequence);
    CHECK_FALSE(h.ed->open_behavior_tree_path("ai/missing.vbt").ok());

    // During Play the selected entity runs the tree; the editor shows its statuses.
    auto& s = h.ed->edit_scene();
    const auto e = s.create("Guard");
    s.world().add<ai::BehaviorTreeComponent>(e, ai::BehaviorTreeComponent{.tree = "ai/guard.vbt"});
    h.ed->select(e, false);
    h.frames(2); // the inspector draws the component with its Edit Tree button
    h.ed->play();
    h.frames(6);
    REQUIRE(h.ed->play_ai() != nullptr);
    h.ed->select(e, false);
    scene::Scene& play = h.ed->active_scene();
    const auto pe = play.find(s.uuid(e));
    REQUIRE_FALSE(pe.is_null());
    const auto live = h.ed->play_ai()->debug(play, pe);
    REQUIRE(live);
    CHECK(live->tree == "ai/guard.vbt");
    CHECK(live->nodes.size() == doc->nodes().size());
    h.frames(3); // live overlay draws
    // Saving during Play reloads the tree in the running session.
    doc->begin_edit("key");
    doc->mutable_node(2).key = "finished";
    doc->end_edit();
    REQUIRE(h.ed->save_behavior_tree().ok());
    h.frames(4);
    const auto* bb = h.ed->play_ai()->blackboard(play, pe);
    REQUIRE(bb);
    CHECK(bb->has("finished"));
    h.ed->stop();
    h.frames(2);
}

TEST_CASE("behaviour tree document: reparent moves subtrees, refuses loops and full parents, one undo step") {
    using ai::NodeType;
    editor::BehaviorTreeDocument doc; // selector { wait }
    auto seq = doc.add_child(0, NodeType::Sequence);
    REQUIRE(seq.ok());
    REQUIRE(doc.add_child(*seq, NodeType::Set).ok());
    auto inv = doc.add_child(0, NodeType::Inverter);
    REQUIRE(inv.ok());
    REQUIRE(doc.add_child(*inv, NodeType::Succeed).ok());
    // 0 selector, 1 wait, 2 sequence, 3 set, 4 invert, 5 succeed
    REQUIRE(doc.nodes().size() == 6);
    CHECK(doc.is_descendant(3, 2));
    CHECK_FALSE(doc.is_descendant(2, 3));

    // Refusals in plain words; nothing changes and no undo step is recorded.
    const auto steps_before = [&] {
        editor::BehaviorTreeDocument copy = doc;
        int n = 0;
        while (copy.undo()) ++n;
        return n;
    };
    const int base = steps_before();
    CHECK(doc.reparent_problem(0, 2) == "the root cannot be moved");
    CHECK(doc.reparent_problem(2, 3) == "a node cannot move inside itself");
    CHECK(doc.reparent_problem(2, 2) == "a node cannot move inside itself");
    CHECK(doc.reparent_problem(1, 3).find("cannot have children") != std::string::npos);
    CHECK(doc.reparent_problem(1, 4).find("already has its one child") != std::string::npos);
    CHECK_FALSE(doc.reparent(1, 4).ok());
    CHECK(doc.reparent_problem(5, 4).empty()); // staying under the same decorator is allowed
    auto same = doc.reparent(5, 4, 0);
    REQUIRE(same.ok());
    CHECK(*same == 5);
    CHECK(steps_before() == base); // a no-op move records nothing

    // Move the wait into the sequence, before the set.
    auto moved = doc.reparent(1, 2, 0);
    REQUIRE(moved.ok());
    // 0 selector, 1 sequence, 2 wait, 3 set, 4 invert, 5 succeed
    CHECK(*moved == 2);
    CHECK(doc.nodes()[2].type == NodeType::Wait);
    CHECK(doc.nodes()[2].depth == 2);
    CHECK(doc.parent_of(2) == 1);
    CHECK(doc.nodes()[3].type == NodeType::Set);
    CHECK(doc.validate().empty());
    CHECK(doc.dirty());
    CHECK(steps_before() == base + 1);
    // Reorder within one parent with an index past the end: appended.
    auto last = doc.reparent(2, 1, 99);
    REQUIRE(last.ok());
    CHECK(doc.nodes()[static_cast<std::size_t>(*last)].type == NodeType::Wait);
    CHECK(*last == 3);
    // Move a whole subtree: the sequence (with both children) goes under nothing else but
    // can move after the invert at the root.
    auto sub = doc.reparent(1, 0, -1);
    REQUIRE(sub.ok());
    CHECK(doc.nodes()[1].type == NodeType::Inverter);
    CHECK(doc.nodes()[static_cast<std::size_t>(*sub)].type == NodeType::Sequence);
    CHECK(doc.nodes()[static_cast<std::size_t>(*sub)].children.size() == 2);
    REQUIRE(doc.undo());
    REQUIRE(doc.undo());
    REQUIRE(doc.undo());
    CHECK(doc.nodes()[1].type == NodeType::Wait);
    CHECK(doc.parent_of(1) == 0);
    CHECK(doc.nodes()[2].type == NodeType::Sequence);
}

TEST_CASE("studio behaviour tree editor: dragging a node on the canvas reparents it") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "BT Drag", "BT Drag", "3d").ok());
    h.frames(2);
    h.ed->show_panel(editor::Panel::BehaviorTreeEditor);
    REQUIRE(h.ed->create_behavior_tree("ai/drag").ok());
    auto* doc = h.ed->behavior_tree_document();
    REQUIRE(doc);
    auto seq = doc->add_child(0, ai::NodeType::Sequence);
    REQUIRE(seq.ok());
    REQUIRE(doc->add_child(*seq, ai::NodeType::Set).ok());
    // 0 selector, 1 wait, 2 sequence, 3 set
    h.frames(4);

    ImGuiIO& io = ImGui::GetIO();
    const auto drag = [&](int node, int onto, float fx) {
        const auto a = h.ed->behavior_tree_node_screen(node);
        const auto b = h.ed->behavior_tree_node_screen(onto);
        REQUIRE(a);
        REQUIRE(b);
        const float sx = a->x + a->z * 0.5f, sy = a->y + a->w * 0.5f;
        const float tx = b->x + b->z * fx, ty = b->y + b->w * 0.5f;
        io.AddMousePosEvent(sx, sy);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int i = 1; i <= 6; ++i) {
            const float t = static_cast<float>(i) / 6.0f;
            io.AddMousePosEvent(sx + (tx - sx) * t, sy + (ty - sy) * t);
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
        io.AddMousePosEvent(-1000, -1000);
        h.frames(1);
    };
    const auto r0 = h.ed->behavior_tree_node_screen(0);
    REQUIRE(r0);
    CHECK(r0->z > 20.0f);

    // Drop the wait on the middle of the sequence: it becomes the sequence's last child.
    drag(1, 2, 0.5f);
    REQUIRE(doc->nodes().size() == 4);
    CHECK(doc->nodes()[1].type == ai::NodeType::Sequence);
    CHECK(doc->nodes()[3].type == ai::NodeType::Wait);
    CHECK(doc->parent_of(3) == 1);
    CHECK(h.ed->behavior_tree_selection() == 3);
    h.frames(2); // layout changes; the canvas redraws

    // Drop it on the left edge of the set: placed before it among the sequence's children.
    drag(3, 2, 0.1f);
    CHECK(doc->nodes()[2].type == ai::NodeType::Wait);
    CHECK(doc->nodes()[3].type == ai::NodeType::Set);
    CHECK(doc->parent_of(2) == 1);
    h.frames(2);

    // A leaf refuses children: dropping the set onto the middle of the wait changes nothing.
    drag(3, 2, 0.5f);
    CHECK(doc->nodes()[2].type == ai::NodeType::Wait);
    CHECK(doc->nodes()[3].type == ai::NodeType::Set);
    // Dragging the sequence into its own child is refused too.
    drag(1, 3, 0.5f);
    CHECK(doc->nodes()[1].type == ai::NodeType::Sequence);
    CHECK(doc->parent_of(1) == 0);

    // Each successful drop is one undo step.
    REQUIRE(doc->undo());
    REQUIRE(doc->undo());
    CHECK(doc->nodes()[1].type == ai::NodeType::Wait);
    CHECK(doc->nodes()[2].type == ai::NodeType::Sequence);
}

TEST_CASE("studio import queue: reimport runs in the background, the panel lists results, cancel and retry") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Queue Game", "Queue Game", "3d").ok());
    auto* q = h.ed->import_queue();
    REQUIRE(q != nullptr);
    CHECK(h.ed->wait_for_imports(std::chrono::minutes(2))); // the project's own assets, queued on open
    const sfs::path tex = h.ed->project()->root() / "assets" / "textures";
    sfs::create_directories(tex);
    auto png = render::encode_png(render::make_checker(64, 4, 0xff3366ccu, 0xff000000u));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(tex / "queued.png", *png).ok());
    REQUIRE(fs::write_text_atomic(tex / "broken.png", "not a png").ok());

    // Reimport returns at once; the work shows in the queue (and the status bar) while it runs.
    q->set_paused(true);
    REQUIRE(h.ed->reimport_assets().ok());
    CHECK(q->progress().queued >= 2);
    h.ed->show_panel(editor::Panel::ImportQueue);
    CHECK(h.ed->panel_open(editor::Panel::ImportQueue));
    h.frames(2);
    CHECK(ImGui::FindWindowByName("Import Queue") != nullptr);

    // Cancelled while paused, then retried.
    CHECK(q->cancel_all() >= 2);
    CHECK(q->progress().cancelled >= 2);
    CHECK_FALSE(q->progress().busy());
    CHECK(q->retry_failed() >= 2);
    q->set_paused(false);
    CHECK(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const auto items = q->items();
    const auto find = [&](std::string_view path) {
        const auto it = std::find_if(items.begin(), items.end(), [&](const assets::ImportItem& i) { return i.path == path; });
        return it == items.end() ? nullptr : &*it;
    };
    const auto* good = find("textures/queued.png");
    const auto* bad = find("textures/broken.png");
    REQUIRE(good);
    REQUIRE(bad);
    // Imported here, or already current when the Assets panel's thumbnail cooked it on demand.
    CHECK((good->state == assets::ImportState::Imported || good->state == assets::ImportState::UpToDate));
    CHECK(bad->state == assets::ImportState::Failed);
    CHECK_FALSE(bad->error.empty());
    // The Studio's database sees the background result as current.
    const auto* rec = h.ed->assets()->find_path("textures/queued.png");
    REQUIRE(rec);
    auto fresh = h.ed->assets()->is_up_to_date(rec->uuid);
    REQUIRE(fresh.ok());
    CHECK(*fresh);
    h.frames(2); // the panel draws finished rows

    // Clear Finished empties the list; a second reimport finds everything but the broken file current.
    q->clear_finished();
    CHECK(q->items().empty());
    REQUIRE(h.ed->reimport_assets().ok());
    CHECK(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const auto again = q->progress();
    CHECK(again.imported == 0);
    CHECK(again.failed == 1);
    CHECK(again.up_to_date + 1 == again.total);
    h.frames(1);
}

#ifdef GAMUT_TEST_PLUGIN_OK
TEST_CASE("studio plugins: editor plugins add undoable commands; Play loads player copies") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    const sfs::path root = h.dir / "Plugin Game";
    REQUIRE(h.ed->create_project(root, "Plugin Game", "3d").ok());
    CHECK(h.ed->plugin_manifests().empty());

    // A plugin folder like `gamut plugins new` makes, holding the test library.
    const sfs::path pdir = root / "plugins" / "tools";
    sfs::create_directories(pdir / "bin");
    const sfs::path lib(GAMUT_TEST_PLUGIN_OK);
    sfs::copy_file(lib, pdir / "bin" / lib.filename());
    std::ofstream(pdir / "tools.vplugin") << std::format(
        R"({{"name":"tools","version":"1.0.0","api":"1.1","libraries":{{"{}":"bin/{}"}}}})", plugin::platform_key(),
        lib.filename().string());
    h.ed->reload_plugins();
    REQUIRE(h.ed->plugin_manifests().size() == 1);
    REQUIRE(h.ed->editor_plugins() != nullptr);
    CHECK(h.ed->editor_plugins()->loaded_count() == 1);
    REQUIRE(h.ed->editor_plugins()->commands().size() == 5);
    h.ed->set_panel_open(editor::Panel::Plugins, true);
    h.frames(3);

    // A command edits the scene as one undo step.
    REQUIRE(h.ed->run_plugin_command("tools.spawn").ok());
    const auto cube = h.ed->active_scene().find_by_name("PluginCube");
    REQUIRE_FALSE(cube.is_null());
    CHECK_FALSE(h.ed->active_scene().find_by_name("PluginCubeChild").is_null());
    h.ed->undo();
    CHECK(h.ed->active_scene().find_by_name("PluginCube").is_null());
    CHECK(h.ed->active_scene().find_by_name("PluginCubeChild").is_null());
    h.ed->redo();
    CHECK_FALSE(h.ed->active_scene().find_by_name("PluginCube").is_null());
    const auto broken = h.ed->run_plugin_command("tools.broken");
    REQUIRE_FALSE(broken.ok());
    CHECK(broken.error().message == "broken failed: nothing selected");
    h.frames(2);

    // Studio extensions (gamut.editor.2, ADR-0966): a panel window drawn with gamut.ui.1, a
    // plugin component type in Add Component with an inspector and a gizmo, all undoable.
    const auto pcube = [&] { return h.ed->active_scene().find_by_name("PluginCube"); };
    const auto panels = h.ed->plugin_panels();
    REQUIRE(panels.size() == 1);
    CHECK(panels[0].title == "Spinner Stats");
    h.ed->set_plugin_panel_open("tools.stats", true);
    h.frames(2);
    CHECK(h.ed->plugin_panel_draws() >= 2);
    const auto report = json::parse(*h.ed->editor_plugins()->call("tools.editor2_report", "null"));
    REQUIRE(report);
    CHECK((*report)["ui"].as_bool()); // Studio serves gamut.ui.1
    CHECK((*report)["panel"].as_number() >= 2);
    CHECK((*report)["refused"].as_number() == (*report)["panel"].as_number()); // panels cannot edit

    const auto choices = h.ed->component_choices(pcube());
    const auto spinner = std::find_if(choices.begin(), choices.end(), [](const auto& c) { return c.id == "test.Spinner"; });
    REQUIRE(spinner != choices.end());
    CHECK(spinner->category == "Plugins");
    CHECK(spinner->name == "Spinner");
    CHECK_FALSE(spinner->present);
    REQUIRE(h.ed->add_component(pcube(), "test.Spinner"));
    CHECK_FALSE(h.ed->add_component(pcube(), "test.Spinner")); // once per entity
    const auto spinner_data = [&]() -> const json::Value* {
        const auto* u = h.ed->active_scene().world().get<scene::UnknownComponents>(pcube());
        if (!u) return nullptr;
        for (const auto& [k, v] : u->components)
            if (k == "test.Spinner") return &v;
        return nullptr;
    };
    REQUIRE(spinner_data());
    CHECK((*spinner_data())["speed"].as_number() == doctest::Approx(1.5));
    h.ed->undo();
    CHECK(spinner_data() == nullptr);
    h.ed->redo();
    REQUIRE(spinner_data());
    json::Value edited = *spinner_data();
    edited.set("speed", 7.0);
    REQUIRE(h.ed->set_plugin_component(pcube(), "test.Spinner", edited).ok());
    CHECK((*spinner_data())["speed"].as_number() == doctest::Approx(7.0));
    CHECK_FALSE(h.ed->set_plugin_component(pcube(), "test.Missing", edited).ok());

    // Selected, its inspector draws through the plugin and its gizmo reaches the viewport.
    h.ed->select(pcube());
    h.frames(3);
    const auto after = json::parse(*h.ed->editor_plugins()->call("tools.editor2_report", "null"));
    CHECK((*after)["inspector"].as_number() >= 1);
    CHECK(h.ed->plugin_gizmo_lines().size() == 33);
    // ADR-1071: the gizmo's handle_point shows a draggable handle; a drag writes the key live
    // and the release is one undo step.
    REQUIRE(h.ed->plugin_handles().size() == 1);
    {
        const auto& hd = h.ed->plugin_handles()[0];
        CHECK(hd.component == "test.Spinner");
        CHECK(hd.key == "target");
        const math::Vec2 vs{800, 600};
        const auto at = h.ed->gizmo_view(vs).project(hd.world);
        REQUIRE(at);
        CHECK_FALSE(h.ed->plugin_handle_press({at->x + 200, at->y + 200}, vs)); // nothing there
        REQUIRE(h.ed->plugin_handle_press(*at, vs));
        CHECK(h.ed->plugin_handle_dragging());
        h.ed->plugin_handle_drag({at->x + 40, at->y + 10}, vs);
        REQUIRE((*spinner_data())["target"].is_array());
        const float moved_x = (*spinner_data())["target"][std::size_t{0}].as_float();
        CHECK(moved_x != doctest::Approx(0.0f));
        CHECK((*spinner_data())["speed"].as_number() == doctest::Approx(7.0)); // other keys kept
        REQUIRE(h.ed->plugin_handle_release());
        CHECK_FALSE(h.ed->plugin_handle_dragging());
        h.ed->undo();
        CHECK((*spinner_data())["target"].is_null());
        h.ed->redo();
        CHECK((*spinner_data())["target"][std::size_t{0}].as_float() == doctest::Approx(moved_x));
        // Cancel puts the handle back without an undo step.
        h.frames(1);
        const auto at2 = h.ed->gizmo_view(vs).project(h.ed->plugin_handles().at(0).world);
        REQUIRE(at2);
        REQUIRE(h.ed->plugin_handle_press(*at2, vs));
        h.ed->plugin_handle_drag({at2->x - 60, at2->y}, vs);
        h.ed->plugin_handle_cancel();
        CHECK((*spinner_data())["target"][std::size_t{0}].as_float() == doctest::Approx(moved_x));
        CHECK_FALSE(h.ed->plugin_handle_release()); // no drag left
    }
    REQUIRE(h.ed->remove_plugin_component(pcube(), "test.Spinner"));
    CHECK(spinner_data() == nullptr);
    h.ed->undo();
    CHECK(spinner_data() != nullptr);
    h.ed->set_plugin_panel_open("tools.stats", false);
    h.frames(1);

    // Play swaps the editor copy for a fresh player copy (no editor interface, no commands).
    h.ed->play();
    h.frames(2);
    CHECK(h.ed->editor_plugins() == nullptr);
    REQUIRE(h.ed->play_plugins() != nullptr);
    CHECK(h.ed->play_plugins()->loaded_count() == 1);
    CHECK(h.ed->play_plugins()->commands().empty());
    CHECK(*h.ed->play_plugins()->call("tools.has_editor", "null") == "false");
    CHECK_FALSE(h.ed->run_plugin_command("tools.spawn").ok());
    h.ed->stop();
    h.frames(2);
    CHECK(h.ed->play_plugins() == nullptr);
    REQUIRE(h.ed->play_plugin_statuses().size() == 1);
    CHECK(h.ed->play_plugin_statuses()[0].state == plugin::State::Loaded);
    REQUIRE(h.ed->editor_plugins() != nullptr);
    CHECK(h.ed->editor_plugins()->loaded_count() == 1);

    // Disabling writes the manifest and unloads; enabling brings it back.
    REQUIRE(h.ed->set_plugin_enabled("tools", false).ok());
    CHECK(h.ed->editor_plugins()->loaded_count() == 0);
    CHECK(h.ed->editor_plugins()->commands().empty());
    REQUIRE(h.ed->set_plugin_enabled("tools", true).ok());
    CHECK(h.ed->editor_plugins()->loaded_count() == 1);

    // New Plugin scaffolds a folder; it shows as unbuilt until compiled.
    REQUIRE(h.ed->create_plugin("my_tool").ok());
    CHECK(sfs::exists(root / "plugins" / "my_tool" / "my_tool.vplugin"));
    CHECK(h.ed->plugin_manifests().size() == 2);
    CHECK_FALSE(h.ed->create_plugin("my_tool").ok());
    h.frames(3);

    // Automatic hot reload (ADR-0707): the loaded library is a shadow copy, so a rebuild can
    // overwrite the original; once the change settles the editor plugins reload by themselves.
    const sfs::path built = pdir / "bin" / lib.filename();
    const sfs::path shadow = root / ".gamut" / "cache" / "plugins";
    CHECK(sfs::is_directory(shadow));
    CHECK_FALSE(sfs::is_empty(shadow));
    CHECK(h.ed->editor_plugins()->status("tools")->library == built);
    // Compare load generations, not manager addresses: the replacement manager is allocated
    // right after the old one is freed and the allocator may return the same block (macOS did).
    const std::uint64_t before = h.ed->editor_plugin_generation();
    CHECK_FALSE(h.ed->check_plugin_changes(100.0)); // nothing changed
    const auto stamp = sfs::last_write_time(built);
    sfs::copy_file(lib, built, sfs::copy_options::overwrite_existing);
    sfs::last_write_time(built, stamp + std::chrono::seconds(5));
    CHECK_FALSE(h.ed->check_plugin_changes(101.0)); // seen, still settling
    CHECK(h.ed->check_plugin_changes(102.0));
    REQUIRE(h.ed->editor_plugins() != nullptr);
    CHECK(h.ed->editor_plugin_generation() == before + 1);
    CHECK(h.ed->editor_plugins()->loaded_count() == 1);
    CHECK(h.ed->editor_plugins()->commands().size() == 5);
    CHECK_FALSE(h.ed->check_plugin_changes(103.0)); // reported once
    // Turned off, or unloaded on purpose, a change is left alone.
    h.ed->set_auto_reload_plugins(false);
    sfs::last_write_time(built, stamp + std::chrono::seconds(9));
    CHECK_FALSE(h.ed->check_plugin_changes(104.0));
    CHECK_FALSE(h.ed->check_plugin_changes(106.0));
    h.ed->set_auto_reload_plugins(true);
    h.frames(1);

    h.ed->unload_plugins();
    CHECK(h.ed->editor_plugins() == nullptr);
    CHECK_FALSE(h.ed->check_plugin_changes(108.0));
    CHECK_FALSE(h.ed->check_plugin_changes(110.0));
    CHECK(h.ed->editor_plugins() == nullptr);
    h.frames(1);
}
#endif

TEST_CASE("studio UI editor: add elements, preview sizes, drag to move and resize, anchors, undo") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "UI Game", "UI Game", "2d").ok());
    h.frames(2);
    h.ed->new_scene(); // the 2D template's scene already has a HUD canvas
    h.ed->show_panel(editor::Panel::UiEditor);
    h.frames(2); // empty state: no canvas yet
    auto& s = h.ed->active_scene();
    auto& w = s.world();
    CHECK(h.ed->ui_editor_canvas().is_null());

    // Adding a button with no canvas creates both, as one undo step.
    const std::size_t undo_before = h.ed->undo_stack().position();
    const auto button = h.ed->create_ui_element(editor::UiElementKind::Button);
    REQUIRE_FALSE(button.is_null());
    const auto canvas = h.ed->ui_editor_canvas();
    REQUIRE_FALSE(canvas.is_null());
    CHECK(gameui::parent_element(s, button) == canvas);
    CHECK(w.has<gameui::UiButtonComponent>(button));
    CHECK(w.get<gameui::UiTextComponent>(button)->text == "Button");
    CHECK(h.ed->undo_stack().position() == undo_before + 1);
    REQUIRE(h.ed->selection().size() == 1);
    CHECK(h.ed->selection()[0] == s.uuid(button));
    h.frames(3);

    // The preview renders at the canvas reference size with the button drawn in its place.
    REQUIRE(h.ed->ui_editor_texture().valid());
    const auto* desc = gpu().ctx->device().describe(h.ed->ui_editor_texture());
    REQUIRE(desc);
    CHECK(desc->width == 1280);
    CHECK(desc->height == 720);
    const auto pr = h.ed->ui_editor_preview_rect(button);
    REQUIRE(pr);
    CHECK(pr->x == doctest::Approx(640 - 120));
    CHECK(pr->w == doctest::Approx(240));
    {
        auto px = gpu().ctx->device().read_texture(h.ed->ui_editor_texture());
        REQUIRE(px.ok());
        test::save_output("ui_editor_preview", 1280, 720, *px);
        const auto bg = test::pixel(*px, 1280, 20, 20);
        const auto on = test::pixel(*px, 1280, 640 - 100, 360 - 20); // inside the button, left of the label
        CHECK(test::channel(bg, 2) < 60);
        CHECK(test::channel(on, 2) > 65); // the button's blue-grey fill (0.30 blue)
    }

    // Undo removes the canvas and the button together; redo brings both back.
    const Uuid canvas_id = s.uuid(canvas);
    h.ed->undo();
    CHECK(s.find(canvas_id).is_null());
    h.ed->redo();
    const auto c2 = h.ed->ui_editor_canvas();
    REQUIRE_FALSE(c2.is_null());
    const auto btn = s.find_by_name("Button");
    REQUIRE_FALSE(btn.is_null());
    h.ed->select(btn);
    h.frames(3);

    // Drag the button with the mouse: one undo step, snapped to the 10-unit grid.
    ImGuiIO& io = ImGui::GetIO();
    const auto drag = [&](float sx, float sy, float dx, float dy) {
        io.AddMousePosEvent(sx, sy);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int i = 1; i <= 5; ++i) {
            io.AddMousePosEvent(sx + dx * static_cast<float>(i) / 5.0f, sy + dy * static_cast<float>(i) / 5.0f);
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
        io.AddMousePosEvent(-1000, -1000);
        h.frames(1);
    };
    const auto before = h.ed->ui_element_rect(btn);
    REQUIRE(before);
    const auto scr = h.ed->ui_editor_element_screen(btn);
    REQUIRE(scr);
    const float z = h.ed->ui_editor_zoom();
    REQUIRE(z > 0.05f);
    const std::size_t pos0 = h.ed->undo_stack().position();
    drag(scr->x + scr->z * 0.3f, scr->y + scr->w * 0.5f, 100.0f * z, 50.0f * z); // 100 x 50 canvas units
    const auto moved = h.ed->ui_element_rect(btn);
    REQUIRE(moved);
    CHECK(moved->x == doctest::Approx(before->x + 100).epsilon(0.02));
    CHECK(moved->y == doctest::Approx(before->y + 50).epsilon(0.02));
    CHECK(std::fmod(moved->x, 10.0f) == doctest::Approx(0.0f));
    CHECK(moved->w == doctest::Approx(before->w));
    CHECK(h.ed->undo_stack().position() == pos0 + 1);

    // Drag the east handle: wider, left edge fixed.
    const auto scr2 = h.ed->ui_editor_element_screen(btn);
    REQUIRE(scr2);
    drag(scr2->x + scr2->z, scr2->y + scr2->w * 0.5f, 60.0f * z, 0.0f);
    const auto wider = h.ed->ui_element_rect(btn);
    REQUIRE(wider);
    CHECK(wider->x == doctest::Approx(moved->x));
    CHECK(wider->w == doctest::Approx(moved->w + 60).epsilon(0.02));
    CHECK(h.ed->undo_stack().position() == pos0 + 2);
    h.ed->undo();
    CHECK(h.ed->ui_element_rect(btn)->w == doctest::Approx(moved->w));
    h.ed->undo();
    CHECK(h.ed->ui_element_rect(btn)->x == doctest::Approx(before->x));

    // Clicking an empty spot selects the canvas.
    const auto cs = h.ed->ui_editor_element_screen(c2);
    REQUIRE(cs);
    io.AddMousePosEvent(cs->x + 8, cs->y + 8);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    h.frames(1);
    REQUIRE(h.ed->selection().size() == 1);
    CHECK(h.ed->selection()[0] == s.uuid(c2));

    // Anchor presets keep the element in place; with Top Left it keeps its size on a wider screen.
    const auto keep = h.ed->ui_element_rect(btn);
    REQUIRE(h.ed->apply_ui_anchor_preset(btn, editor::UiAnchorPreset::TopLeft));
    const auto* rc = w.get<gameui::UiRectComponent>(btn);
    CHECK(rc->anchor_min.x == 0.0f);
    CHECK(rc->pivot.y == 0.0f);
    const auto same = h.ed->ui_element_rect(btn);
    CHECK(same->x == doctest::Approx(keep->x));
    CHECK(same->y == doctest::Approx(keep->y));
    REQUIRE(h.ed->apply_ui_anchor_preset(btn, editor::UiAnchorPreset::StretchAll));
    CHECK(w.get<gameui::UiRectComponent>(btn)->anchor_max.x == 1.0f);
    CHECK(h.ed->ui_element_rect(btn)->w == doctest::Approx(keep->w));

    // Phone portrait preview re-renders at that size; the stretched button follows the width.
    h.ed->set_ui_preview_size(1080, 2340);
    h.frames(3);
    desc = gpu().ctx->device().describe(h.ed->ui_editor_texture());
    REQUIRE(desc);
    CHECK(desc->width == 1080);
    CHECK(desc->height == 2340);
    REQUIRE(h.ed->ui_editor_preview_rect(btn));
    h.ed->set_ui_preview_size(0, 0);
    h.frames(2);

    // Elements in a layout group only resize.
    const auto list = h.ed->create_ui_element(editor::UiElementKind::VerticalLayout, c2);
    const auto text = h.ed->create_ui_element(editor::UiElementKind::Text, list);
    REQUIRE_FALSE(text.is_null());
    CHECK(gameui::placed_by_layout(s, text));
    CHECK_FALSE(h.ed->apply_ui_anchor_preset(text, editor::UiAnchorPreset::Center));
    REQUIRE(h.ed->set_ui_element_rect(text, {500, 500, 280, 48}));
    CHECK(w.get<gameui::UiRectComponent>(text)->size.y == doctest::Approx(48));
    CHECK(w.get<gameui::UiRectComponent>(text)->position.x == doctest::Approx(0));
    h.frames(2);

    // Several elements: align, distribute, match size and move together, each one undo step.
    {
        REQUIRE(h.ed->set_ui_element_rect(list, {900, 20, 320, 400})); // out of the way of the boxes below
        const auto pa = h.ed->create_ui_element(editor::UiElementKind::Panel, c2);
        const auto pb = h.ed->create_ui_element(editor::UiElementKind::Panel, c2);
        const auto pc = h.ed->create_ui_element(editor::UiElementKind::Panel, c2);
        REQUIRE(h.ed->set_ui_element_rect(pa, {100, 500, 100, 40}));
        REQUIRE(h.ed->set_ui_element_rect(pb, {300, 560, 60, 60}));
        REQUIRE(h.ed->set_ui_element_rect(pc, {700, 520, 140, 30}));
        h.frames(2);
        const std::array<scene::Entity, 3> group{pa, pb, pc};
        const std::size_t u0 = h.ed->undo_stack().position();
        REQUIRE(h.ed->align_ui_elements(group, editor::UiAlign::Top));
        CHECK(h.ed->ui_element_rect(pb)->y == doctest::Approx(500));
        CHECK(h.ed->ui_element_rect(pc)->y == doctest::Approx(500));
        CHECK(h.ed->ui_element_rect(pc)->x == doctest::Approx(700)); // the other axis stays
        CHECK(h.ed->undo_stack().position() == u0 + 1);
        REQUIRE(h.ed->align_ui_elements(group, editor::UiAlign::Right));
        CHECK(h.ed->ui_element_rect(pa)->x == doctest::Approx(740));
        CHECK(h.ed->ui_element_rect(pb)->x == doctest::Approx(780));
        h.ed->undo();
        CHECK(h.ed->ui_element_rect(pa)->x == doctest::Approx(100));
        REQUIRE(h.ed->align_ui_elements(group, editor::UiAlign::CenterY));
        // Bounds 500..540 (pb is 60 high: 500..560): centre 530.
        CHECK(h.ed->ui_element_rect(pa)->y == doctest::Approx(510));
        CHECK(h.ed->ui_element_rect(pb)->y == doctest::Approx(500));
        // Distribute: the outer two stay, the gaps become equal ((840 - 100 - 300) / 2 = 220).
        REQUIRE(h.ed->distribute_ui_elements(group, editor::UiDistribute::Horizontal));
        CHECK(h.ed->ui_element_rect(pa)->x == doctest::Approx(100));
        CHECK(h.ed->ui_element_rect(pb)->x == doctest::Approx(420));
        CHECK(h.ed->ui_element_rect(pc)->x == doctest::Approx(700));
        CHECK_FALSE(h.ed->distribute_ui_elements(std::span(group).first(2), editor::UiDistribute::Horizontal));
        // Match size copies the first element's size; the top-left stays.
        REQUIRE(h.ed->match_ui_element_size(group, editor::UiMatchSize::Width));
        CHECK(h.ed->ui_element_rect(pb)->w == doctest::Approx(100));
        CHECK(h.ed->ui_element_rect(pb)->h == doctest::Approx(60));
        CHECK(h.ed->ui_element_rect(pb)->x == doctest::Approx(420));
        REQUIRE(h.ed->match_ui_element_size(group, editor::UiMatchSize::Both));
        CHECK(h.ed->ui_element_rect(pc)->h == doctest::Approx(40));
        // One element aligns with its parent (the 1280 x 720 canvas).
        REQUIRE(h.ed->align_ui_elements(std::span(group).first(1), editor::UiAlign::Right));
        CHECK(h.ed->ui_element_rect(pa)->x == doctest::Approx(1180));
        REQUIRE(h.ed->align_ui_elements(std::span(group).first(1), editor::UiAlign::Left));
        CHECK(h.ed->ui_element_rect(pa)->x == doctest::Approx(0));
        // Layout-placed elements do not move; a group of only those is refused.
        const std::array<scene::Entity, 1> only_text{text};
        CHECK_FALSE(h.ed->align_ui_elements(only_text, editor::UiAlign::Left));
        CHECK_FALSE(h.ed->move_ui_elements(only_text, 5, 5));
        // A listed child moves with its listed parent, not twice.
        const auto child = h.ed->create_ui_element(editor::UiElementKind::Image, pb);
        REQUIRE_FALSE(child.is_null());
        REQUIRE(h.ed->set_ui_element_rect(child, {10, 10, 20, 20})); // inside pb
        h.frames(2);
        const float child_x = h.ed->ui_element_rect(child)->x;
        const float pb_x = h.ed->ui_element_rect(pb)->x;
        const std::array<scene::Entity, 2> parent_child{pb, child};
        const std::size_t u1 = h.ed->undo_stack().position();
        REQUIRE(h.ed->move_ui_elements(parent_child, 30, 0));
        CHECK(h.ed->ui_element_rect(pb)->x == doctest::Approx(pb_x + 30));
        CHECK(h.ed->ui_element_rect(child)->x == doctest::Approx(child_x));
        CHECK(h.ed->undo_stack().position() == u1 + 1);
        h.ed->undo();
        CHECK(h.ed->ui_element_rect(pb)->x == doctest::Approx(pb_x));
        h.frames(2);

        // Mouse: Shift+click picks (Ctrl+left click is a right click on macOS) two elements, dragging one moves both as one undo step.
        h.ed->select(pa);
        h.frames(2);
        const auto sa = h.ed->ui_editor_element_screen(pa);
        const auto sc = h.ed->ui_editor_element_screen(pc);
        REQUIRE(sa);
        REQUIRE(sc);
        io.AddKeyEvent(ImGuiMod_Shift, true);
        io.AddMousePosEvent(sc->x + sc->z * 0.5f, sc->y + sc->w * 0.5f);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(1);
        io.AddKeyEvent(ImGuiMod_Shift, false);
        h.frames(1);
        REQUIRE(h.ed->ui_editor_selection().size() == 2);
        const auto ra = *h.ed->ui_element_rect(pa);
        const auto rcx = *h.ed->ui_element_rect(pc);
        const std::size_t u2 = h.ed->undo_stack().position();
        drag(sa->x + sa->z * 0.5f, sa->y + sa->w * 0.5f, 0.0f, -100.0f * z);
        CHECK(h.ed->ui_element_rect(pa)->y == doctest::Approx(ra.y - 100).epsilon(0.02));
        CHECK(h.ed->ui_element_rect(pc)->y == doctest::Approx(rcx.y - 100).epsilon(0.02));
        CHECK(h.ed->ui_element_rect(pc)->x == doctest::Approx(rcx.x));
        CHECK(h.ed->undo_stack().position() == u2 + 1);
        h.ed->undo();
        CHECK(h.ed->ui_element_rect(pc)->y == doctest::Approx(rcx.y));
        h.frames(2);

        // A box dragged from an empty spot selects what it touches (outermost elements only).
        const auto sb = h.ed->ui_editor_element_screen(pb);
        const auto sc2 = h.ed->ui_editor_element_screen(pc);
        REQUIRE(sb);
        REQUIRE(sc2);
        const float bx0 = sb->x - 6.0f, by0 = std::min(sb->y, sc2->y) - 6.0f;
        drag(bx0, by0, (sc2->x + 4.0f) - bx0, (std::max(sb->y + sb->w, sc2->y + sc2->w) + 4.0f) - by0);
        auto picked = h.ed->ui_editor_selection();
        CHECK(picked.size() == 2);
        CHECK(std::ranges::find(picked, pb) != picked.end());
        CHECK(std::ranges::find(picked, pc) != picked.end());
        CHECK(std::ranges::find(picked, child) == picked.end());

        // Several elements resize as one box and take anchors together (ADR-1221).
        const std::array<scene::Entity, 2> pair{pb, pc};
        const auto gb = h.ed->ui_elements_bounds(pair);
        REQUIRE(gb);
        const auto rb0 = *h.ed->ui_element_rect(pb), rc0 = *h.ed->ui_element_rect(pc);
        const std::size_t u3 = h.ed->undo_stack().position();
        REQUIRE(h.ed->resize_ui_elements(pair, {gb->x, gb->y, gb->w * 2, gb->h}));
        CHECK(h.ed->undo_stack().position() == u3 + 1);
        CHECK(h.ed->ui_element_rect(pb)->w == doctest::Approx(rb0.w * 2));
        CHECK(h.ed->ui_element_rect(pc)->x == doctest::Approx(rc0.x + (rc0.x - std::min(rb0.x, rc0.x))));
        CHECK(h.ed->ui_element_rect(pc)->h == doctest::Approx(rc0.h));
        h.ed->undo();
        CHECK(h.ed->ui_element_rect(pb)->w == doctest::Approx(rb0.w));
        CHECK_FALSE(h.ed->resize_ui_elements(only_text, {0, 0, 10, 10}));
        h.frames(2);
        // The group's box has its own handles: dragging the bottom-right one widens both.
        const auto qb = h.ed->ui_editor_element_screen(pb), qc = h.ed->ui_editor_element_screen(pc);
        REQUIRE(qb);
        REQUIRE(qc);
        const float gx1 = std::max(qb->x + qb->z, qc->x + qc->z), gy1 = std::max(qb->y + qb->w, qc->y + qc->w);
        drag(gx1, gy1, 50.0f * z, 0.0f);
        CHECK(h.ed->ui_element_rect(pb)->w == doctest::Approx(rb0.w * (gb->w + 50) / gb->w).epsilon(0.05));
        CHECK(h.ed->ui_element_rect(pc)->w == doctest::Approx(rc0.w * (gb->w + 50) / gb->w).epsilon(0.05));
        CHECK(h.ed->undo_stack().position() == u3 + 1); // one step (the resize above was undone)
        h.ed->undo();
        CHECK(h.ed->ui_element_rect(pc)->w == doctest::Approx(rc0.w));
        REQUIRE(h.ed->apply_ui_anchor_preset(std::span<const scene::Entity>(pair), editor::UiAnchorPreset::TopLeft));
        CHECK(w.get<gameui::UiRectComponent>(pb)->anchor_max.x == 0.0f);
        CHECK(w.get<gameui::UiRectComponent>(pc)->anchor_max.x == 0.0f);
        CHECK(h.ed->ui_element_rect(pc)->x == doctest::Approx(rc0.x));
        h.frames(2);
    }

    // Every kind can be added and the window draws with it; Play makes the editor view-only.
    for (int k = static_cast<int>(editor::UiElementKind::Panel); k <= static_cast<int>(editor::UiElementKind::ScrollView); ++k)
        CHECK_FALSE(h.ed->create_ui_element(static_cast<editor::UiElementKind>(k), c2).is_null());
    h.frames(2);
    h.ed->play();
    h.frames(2);
    CHECK(h.ed->create_ui_element(editor::UiElementKind::Panel).is_null());
    h.ed->stop();
    h.frames(2);
}

TEST_CASE("studio area light: create from the command palette, edit in the Inspector, draw its outline, undo") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    const sfs::path root = h.dir / "Area Game";
    REQUIRE(h.ed->create_project(root, "Area Game", "3d").ok());
    auto& w = h.ed->edit_scene().world();
    const std::size_t before = (w.alive_count() - w.count<scene::TransientComponent>());
    CHECK(h.ed->run_command("Entity: Create Area Light"));
    CHECK((w.alive_count() - w.count<scene::TransientComponent>()) == before + 1);
    const scene::Entity panel = h.ed->selected(); // new entities are selected
    REQUIRE_FALSE(panel.is_null());
    const auto* l = w.get<scene::LightComponent>(panel);
    REQUIRE(l != nullptr);
    CHECK(l->type == scene::LightComponent::Type::Area);
    CHECK(l->width == doctest::Approx(2.0f));
    CHECK(l->height == doctest::Approx(1.0f));
    CHECK_FALSE(l->baked);
    CHECK(w.get<scene::Name>(panel)->value == "Area Light");
    // Selected: the Inspector shows its fields and the viewport draws its outline.
    h.ed->show_panel(editor::Panel::Inspector);
    h.frames(3);
    // As a spot light the Inspector also shows the Cookie texture field (ADR-0195); an unknown
    // cookie id is drawn without crashing and survives the frames.
    auto* spot = w.get<scene::LightComponent>(panel);
    spot->type = scene::LightComponent::Type::Spot;
    const Uuid cookie = Uuid::generate();
    spot->cookie = cookie;
    h.frames(3);
    CHECK(w.get<scene::LightComponent>(panel)->cookie == cookie);
    CHECK(h.ed->run_command("Edit: Undo"));
    CHECK((w.alive_count() - w.count<scene::TransientComponent>()) == before);
}

TEST_CASE("studio: graph canvas selection, clipboard, align, reroute, search and Switch cases (ADR-0360)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path root = h.dir / "GraphCanvas";
    REQUIRE(h.ed->create_project(root, "GraphCanvas", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto id = ed.create_graph("scripts/Canvas.vgraph");
    REQUIRE(id.ok());
    REQUIRE(ed.open_graph_editor(*id).ok());
    const std::uint32_t start = 1, log = 2; // the starter graph: On Start -> Log

    // Selection: select, select all, rectangle query; unknown ids are dropped.
    ed.graph_select({log, 9999});
    REQUIRE(ed.graph_selection().size() == 1);
    CHECK(ed.graph_selected_node() == log);
    ed.graph_select_all();
    CHECK(ed.graph_selection().size() == ed.editing_graph().nodes.size());
    const auto* ln = ed.editing_graph().node(log);
    const auto hit = ed.graph_nodes_in_rect(ln->x - 1, ln->y - 1, ln->x + 1, ln->y + 1);
    CHECK(std::ranges::find(hit, log) != hit.end());
    CHECK(ed.graph_nodes_in_rect(-90000, -90000, -89000, -89000).empty());

    // Copy + paste keeps the internal link and gets fresh ids; one undo removes the paste.
    ed.graph_select({start, log});
    const std::string clip = ed.graph_copy_selection();
    CHECK(clip.find("gamut_graph_clipboard") != std::string::npos);
    const std::size_t nodes_before = ed.editing_graph().nodes.size(), links_before = ed.editing_graph().links.size();
    const auto pasted = ed.graph_paste(clip, 400, 400);
    REQUIRE(pasted.size() == 2);
    CHECK(ed.editing_graph().nodes.size() == nodes_before + 2);
    CHECK(ed.editing_graph().links.size() == links_before + 1);
    CHECK(ed.graph_selection().size() == 2);
    CHECK(ed.graph_paste("not a graph", 0, 0).empty());
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().nodes.size() == nodes_before);
    // Duplicate and delete selection.
    ed.graph_select({log});
    const auto dup = ed.graph_duplicate_selection();
    REQUIRE(dup.size() == 1);
    CHECK(ed.editing_graph().node(dup[0])->type == "debug.log");
    REQUIRE(ed.graph_delete_selection());
    CHECK(ed.editing_graph().node(dup[0]) == nullptr);

    // Align left and distribute.
    const auto a = ed.graph_add_node("math.add", 100, 0);
    const auto b = ed.graph_add_node("math.add", 160, 200);
    const auto c = ed.graph_add_node("math.add", 220, 900);
    ed.graph_select({a, b, c});
    REQUIRE(ed.graph_align_selection(gamut::editor::Editor::GraphAlign::Left));
    CHECK(ed.editing_graph().node(b)->x == doctest::Approx(100));
    CHECK(ed.editing_graph().node(c)->x == doctest::Approx(100));
    REQUIRE(ed.graph_distribute_selection(false));
    const float gap1 = ed.editing_graph().node(b)->y - ed.editing_graph().node(a)->y;
    const float gap2 = ed.editing_graph().node(c)->y - ed.editing_graph().node(b)->y;
    CHECK(gap1 == doctest::Approx(gap2).epsilon(0.05));

    // Reroute knot on the exec wire On Start -> Log keeps the program the same.
    graph::GraphLink exec_link{};
    for (const auto& l : ed.editing_graph().links)
        if (l.from_node == start && l.to_node == log) exec_link = l;
    REQUIRE(exec_link.from_node == start);
    const auto knot = ed.graph_insert_reroute(exec_link, 200, 0);
    REQUIRE(knot != 0);
    CHECK(ed.editing_graph().node(knot)->type == "flow.reroute");
    CHECK(ed.graph_insert_reroute(exec_link, 0, 0) == 0); // that link is gone now
    CHECK(ed.graph_diagnostics().empty());
    REQUIRE(ed.graph_break_pin_links(knot, "out", true));
    CHECK(std::ranges::none_of(ed.editing_graph().links, [&](const graph::GraphLink& l) { return l.from_node == knot; }));

    // Search ranks title-prefix matches first.
    const auto found = ed.graph_search_nodes("switch");
    REQUIRE_FALSE(found.empty());
    CHECK(found.front()->title.starts_with("Switch"));
    CHECK(ed.graph_search_nodes("zzqqxx").empty());

    // Switch cases: removing a case prunes the link from its pin.
    const auto sw = ed.graph_add_node("flow.switch_int", 0, 600);
    REQUIRE(ed.graph_set_config(sw, "cases", json::Value(json::Array{json::Value(1.0), json::Value(2.0)})));
    const auto tag = ed.graph_add_node("tag.add", 300, 600);
    REQUIRE(ed.graph_connect(sw, "case_1", tag, "in"));
    REQUIRE(ed.graph_set_config(sw, "cases", json::Value(json::Array{json::Value(1.0)})));
    CHECK(std::ranges::none_of(ed.editing_graph().links, [&](const graph::GraphLink& l) { return l.from_node == sw && l.from_pin == "case_1"; }));

    // Variables: drop a Get/Set node; Promote to Variable from an input keeps its value.
    REQUIRE(ed.graph_add_variable({"speed", graph::PinType::Number, json::Value(3.0), true}));
    const auto getter = ed.graph_add_variable_node("speed", false, 0, 800);
    REQUIRE(getter != 0);
    CHECK(ed.editing_graph().node(getter)->type == "variable.get");
    CHECK(ed.graph_add_variable_node("nope", true, 0, 0) == 0);
    const auto mul = ed.graph_add_node("math.multiply", 400, 800);
    REQUIRE(ed.graph_set_literal(mul, "b", json::Value(4.0)));
    const auto promoted = ed.graph_promote_to_variable(mul, "b", false);
    REQUIRE(promoted != 0);
    const auto* pv = ed.editing_graph().variable("b");
    REQUIRE(pv != nullptr);
    CHECK(pv->type == graph::PinType::Number);
    CHECK(pv->default_value.as_number() == doctest::Approx(4.0));
    CHECK(std::ranges::any_of(ed.editing_graph().links, [&](const graph::GraphLink& l) {
        return l.from_node == promoted && l.to_node == mul && l.to_pin == "b";
    }));
    const auto setter = ed.graph_promote_to_variable(mul, "result", true);
    REQUIRE(setter != 0);
    CHECK(ed.editing_graph().node(setter)->type == "variable.set");
    CHECK(ed.editing_graph().variable("result") != nullptr);
    CHECK(ed.graph_promote_to_variable(log, "in", false) == 0); // exec pins cannot be promoted
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().variable("result") == nullptr);

    // A Math Expression's pins follow its formula, and a broken one is reported on the node.
    const auto ex = ed.graph_add_node("math.expression", 0, 1000);
    REQUIRE(ed.graph_set_config(ex, "expression", json::Value("speed * 2 + sin(t)")));
    CHECK(ed.editing_graph().input_pins(*ed.editing_graph().node(ex)).size() == 2);

    // Zoom clamps; framing works with and without a selection; the canvas draws.
    ed.set_graph_zoom(100.0f);
    CHECK(ed.graph_zoom() == doctest::Approx(2.5f));
    ed.set_graph_zoom(0.0f);
    CHECK(ed.graph_zoom() == doctest::Approx(0.2f));
    ed.graph_frame(true);
    ed.graph_select({sw});
    ed.graph_frame(false);
    h.frames(3);
    CHECK(ed.graph_zoom() >= 0.2f);
}

TEST_CASE("studio: Collapse to Function moves nodes into a function and keeps the program (ADR-0365)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path root = h.dir / "Collapse";
    REQUIRE(h.ed->create_project(root, "Collapse", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto id = ed.create_graph("scripts/Collapse.vgraph");
    REQUIRE(id.ok());
    REQUIRE(ed.open_graph_editor(*id).ok());
    const std::uint32_t start = 1, log = 2; // the starter graph: On Start -> Log
    // On Start -> [Add Tag (tag = Join(text, "!"))] -> Log(message = Join.text)
    const auto join = ed.graph_add_node("string.concat", 200, 160);
    REQUIRE(join != 0);
    const auto tag = ed.graph_add_node("tag.add", 300, 0);
    const auto txt = ed.graph_add_node("const.string", 0, 160);
    REQUIRE(ed.graph_set_literal(txt, "value", json::Value("Hi")));
    REQUIRE(ed.graph_set_literal(join, "b", json::Value("!")));
    REQUIRE(ed.graph_connect(txt, "value", join, "a"));
    REQUIRE(ed.graph_connect(join, "text", tag, "tag"));
    REQUIRE(ed.graph_connect(start, "out", tag, "in"));
    REQUIRE(ed.graph_connect(tag, "out", log, "in"));
    REQUIRE(ed.graph_connect(join, "text", log, "message"));
    REQUIRE(ed.graph_diagnostics().empty());

    // Refusals explain themselves.
    std::string why;
    ed.graph_select({start});
    CHECK(ed.graph_collapse_to_function({}, &why) == 0);
    CHECK(why.find("event") != std::string::npos);
    ed.graph_select({join});
    CHECK(ed.graph_collapse_to_function({}, &why) == 0);
    CHECK(why.find("exec") != std::string::npos);

    const std::size_t links_before = ed.editing_graph().links.size();
    ed.graph_select({tag, join});
    const auto call = ed.graph_collapse_to_function("make_tag", &why);
    INFO(why);
    REQUIRE(call != 0);
    const auto* fn = ed.editing_graph().function("make_tag");
    REQUIRE(fn != nullptr);
    REQUIRE(fn->inputs.size() == 1);  // the text from outside
    REQUIRE(fn->outputs.size() == 1); // Join's text, used by Log
    CHECK(fn->inputs[0].type == graph::PinType::String);
    const auto& g = ed.editing_graph();
    const auto linked = [&](std::uint32_t a, std::string_view ap, std::uint32_t b, std::string_view bp) {
        return std::ranges::any_of(g.links, [&](const graph::GraphLink& l) { return l.from_node == a && l.from_pin == ap && l.to_node == b && l.to_pin == bp; });
    };
    CHECK(linked(start, "out", call, "in"));
    CHECK(linked(call, "out", log, "in"));
    CHECK(linked(call, fn->outputs[0].name, log, "message"));
    CHECK(linked(txt, "value", call, fn->inputs[0].name));
    CHECK(g.node(tag)->y > g.node(log)->y); // the body moved below the graph
    CHECK(ed.graph_diagnostics().empty());
    CHECK(ed.editing_graph().comments.size() == 1);
    // One undo restores the original wiring.
    REQUIRE(ed.graph_undo());
    CHECK(ed.editing_graph().function("make_tag") == nullptr);
    CHECK(ed.editing_graph().links.size() == links_before);
    REQUIRE(ed.graph_redo());
    h.frames(2);
}

TEST_CASE("studio: graph find matches titles, values and comments in reading order") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path root = h.dir / "Find";
    REQUIRE(h.ed->create_project(root, "Find", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto id = ed.create_graph("scripts/Find.vgraph");
    REQUIRE(id.ok());
    REQUIRE(ed.open_graph_editor(*id).ok());
    const std::uint32_t log = 2;
    REQUIRE(ed.graph_set_literal(log, "message", json::Value("Hello Door")));
    const auto low = ed.graph_add_node("string.concat", 100, 400);
    const auto high = ed.graph_add_node("string.concat", 100, -300);
    REQUIRE(ed.graph_set_literal(low, "a", json::Value("door")));
    REQUIRE(ed.graph_add_comment_around({high}));
    CHECK(ed.graph_find("").empty());
    CHECK(ed.graph_find("   ").empty());
    CHECK(ed.graph_find("no such thing").empty());
    const auto doors = ed.graph_find("DOOR");
    REQUIRE(doors.size() == 2);
    CHECK(doors[0].node == log); // y order: Log (starter row) before the low Join
    CHECK(doors[0].text.find("message") != std::string::npos);
    CHECK(doors[1].node == low);
    const auto joins = ed.graph_find("join");
    REQUIRE(joins.size() == 2);
    CHECK(joins[0].node == high);
    CHECK(ed.graph_find("on start").size() == 1);
    // A comment frame is found by its text and can be focused.
    std::string frame_text = ed.editing_graph().comments.at(0).text;
    REQUIRE(!frame_text.empty());
    const auto frames = ed.graph_find(frame_text);
    REQUIRE(!frames.empty());
    const auto frame_hit = std::ranges::find_if(frames, [](const auto& f) { return f.node == 0; });
    REQUIRE(frame_hit != frames.end());
    ed.graph_focus_hit(*frame_hit);
    ed.graph_focus_hit(doors[1]);
    CHECK(ed.graph_selection() == std::vector<std::uint32_t>{low});
    h.frames(2);
}

TEST_CASE("demo timelines parse actions and reject mistakes by line (ADR-0396)") {
    using gamut::editor::DemoAction;
    auto ok = gamut::editor::parse_demo_script(
        "# tour\n0 lesson 2d\n1.5 step   # floor\n\n20 play\n21 key D down\n22.5 key D up\n23 tap Space\n24 select Main Camera\n"
        "25 notify Well done!\n30 stop\n31 save\n32 quit\n");
    REQUIRE(ok.ok());
    const auto& a = ok.value();
    REQUIRE(a.size() == 11);
    CHECK(a[0].kind == DemoAction::Kind::Lesson);
    CHECK(a[0].arg == "2d");
    CHECK(a[1].time == doctest::Approx(1.5));
    CHECK(a[1].kind == DemoAction::Kind::Step);
    CHECK(a[3].kind == DemoAction::Kind::Key);
    CHECK(a[3].arg == "D");
    CHECK(a[3].down);
    CHECK_FALSE(a[4].down);
    CHECK(a[5].kind == DemoAction::Kind::Tap);
    CHECK(a[6].arg == "Main Camera");
    CHECK(a[7].arg == "Well done!");
    CHECK(a[10].kind == DemoAction::Kind::Quit);
    for (const char* bad : {"x step\n", "1 step\n0 play\n", "1 dance\n", "1 lesson 4d\n", "1 key D sideways\n", "1 play now\n", "1 select\n"}) {
        auto r = gamut::editor::parse_demo_script(bad);
        CHECK_FALSE(r.ok());
        if (!r.ok()) CHECK(r.error().message.starts_with("demo line"));
    }
    CHECK(gamut::editor::parse_demo_script("1 step\n0 play\n").error().message.starts_with("demo line 2"));
}

TEST_CASE("demo pointer aims at the control each action presses (ADR-0400)") {
    using gamut::editor::DemoAction;
    auto ok = gamut::editor::parse_demo_script("0 lesson 3d\n1 step\n2 play\n3 key W down\n4 key W up\n5 stop\n6 pointer off\n7 save\n8 quit\n");
    REQUIRE(ok.ok());
    CHECK(ok.value()[6].kind == DemoAction::Kind::Pointer);
    CHECK_FALSE(ok.value()[6].down);
    const gamut::editor::DemoDirector d(ok.value());
    CHECK(d.target(0).empty());
    CHECK(d.target(1) == "lesson.step");
    CHECK(d.target(2) == "toolbar.play");
    CHECK(d.target(3) == "viewport"); // first key after Play clicks into the game
    CHECK(d.target(4).empty());
    CHECK(d.target(5) == "toolbar.stop");
    CHECK(d.target(7) == "toolbar.save");
    CHECK_FALSE(gamut::editor::parse_demo_script("1 pointer maybe\n").ok());
}

TEST_CASE("demo authoring verbs parse, aim at real controls and reject mistakes (ADR-0490)") {
    using gamut::editor::DemoAction;
    using K = DemoAction::Kind;
    auto ok = gamut::editor::parse_demo_script(
        "0 scene 2d My Level\n1 create sprite Ground\n2 move 0 -3.5 0\n3 scale 2 1 1\n4 rotate 0 0 15\n"
        "5 add Collider2D\n6 set Sprite {\"size\": [18, 1]}\n7 role Player\n8 import art/player.png\n"
        "9 camera 0 0 0 12\n10 camera 0 1 0 14 35 -25\n11 panel assets\n12 chapter Part 1 | The ground\n"
        "13 caption Hold D to run\n14 code scripts/coin.luau\n15 spawn models/crate.glb\n16 delete\n17 rename Floor\n"
        "18 select Ground\n");
    REQUIRE(ok.ok());
    const auto& a = ok.value();
    REQUIRE(a.size() == 19);
    CHECK(a[0].kind == K::Scene);
    CHECK(a[0].arg == "2d");
    CHECK(a[0].arg2 == "My Level");
    CHECK(a[1].kind == K::Create);
    CHECK(a[1].arg == "sprite");
    CHECK(a[1].arg2 == "Ground");
    CHECK(a[2].nums == std::vector<float>{0, -3.5f, 0});
    CHECK(a[6].arg == "Sprite");
    CHECK(a[6].arg2 == "{\"size\": [18, 1]}");
    CHECK(a[10].nums.size() == 6);
    CHECK(a[12].arg == "Part 1 | The ground");
    const gamut::editor::DemoDirector d(a);
    CHECK(d.target(1) == "hierarchy.add");
    CHECK(d.label(1) == "Add > Sprite");
    CHECK(d.target(2) == "card.Transform");
    CHECK(d.target(5) == "inspector.add_component");
    CHECK(d.label(5) == "Add Component > Collider 2D");
    CHECK(d.target(6) == "card.Sprite");
    CHECK(d.target(7) == "role.Player");
    CHECK(d.label(7) == "Make it a... > Player");
    CHECK(d.target(8) == "panel.assets");
    CHECK(d.target(9).empty());
    CHECK(d.target(17) == "inspector.name");
    CHECK(d.target(18) == "entity.Ground");
    for (const char* bad : {"1 create dragon\n", "1 move 1 2\n", "1 scale a b c\n", "1 set Sprite [1]\n", "1 set Sprite\n",
                            "1 role Wizard\n", "1 camera 1 2\n", "1 panel nowhere\n", "1 scene 4d X\n", "1 import\n"}) {
        auto r = gamut::editor::parse_demo_script(bad);
        CHECK_FALSE(r.ok());
        if (!r.ok()) CHECK(r.error().message.starts_with("demo line"));
    }
}

TEST_CASE("demo authoring verbs build a playable level from an empty project (ADR-0490)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Empty", "Empty", "empty2d").ok());
    h.frames(2);
    auto ok = gamut::editor::parse_demo_script(
        "0 scene 2d Level One\n0.1 create sprite Ground\n0.2 move 0 -3.5 0\n0.3 set Sprite {\"size\": [18, 1], \"tint\": [0.3, 0.6, 0.3, 1]}\n"
        "0.4 add RigidBody2D\n0.5 set RigidBody2D {\"type\": \"static\"}\n0.6 set Collider2D {\"size\": [18, 1]}\n"
        "0.7 create sprite\n0.8 move -6 -2 0\n0.9 role Player\n1.0 create sprite\n1.1 move 6 -2.2 0\n1.2 role Goal\n"
        "1.3 chapter Done | it works\n1.4 caption Hello\n1.5 camera 0 -1 0 12\n");
    REQUIRE(ok.ok());
    gamut::editor::DemoDirector d(std::move(ok).value());
    for (int f = 0; f <= 240; ++f) { // 4 s: the camera glide that starts at 1.5 s has settled
        d.update(*h.ed, static_cast<float>(f) / 60.0f);
        h.frames(1);
        d.end_frame();
    }
    auto& s = h.ed->edit_scene();
    CHECK(s.name == "Level One");
    const auto ground = s.find_by_name("Ground");
    REQUIRE_FALSE(ground.is_null());
    CHECK(s.world().get<gamut::scene::Transform>(ground)->position.y == doctest::Approx(-3.5f));
    CHECK(s.world().get<gamut::scene::SpriteComponent>(ground)->size.x == doctest::Approx(18.0f));
    CHECK(s.world().has<gamut::physics::Collider2DComponent>(ground));
    CHECK(s.world().count<gamut::script::PlatformerMovementComponent>() == 1);
    CHECK(s.world().count<gamut::script::GoalComponent>() == 1);
    CHECK(h.ed->camera().view_height == doctest::Approx(12.0f));
    CHECK(std::filesystem::exists(h.dir / "Empty" / "scenes" / "level_one.vscene"));
}

TEST_CASE("start screen: a guided lesson makes its own project in one click (ADR-0401)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    using gamut::editor::Lesson;
    REQUIRE(h.ed->start_lesson_project(Lesson::First3D, h.dir).ok());
    CHECK(h.ed->has_project());
    CHECK(h.ed->lesson() == Lesson::First3D);
    CHECK(h.ed->lesson_step() == 0);
    CHECK(std::filesystem::is_directory(h.dir / "My First 3D Game"));
    h.frames(2);
    h.ed->close_project();
    // The name is taken now, so the next one is numbered instead of failing.
    REQUIRE(h.ed->start_lesson_project(Lesson::First3D, h.dir).ok());
    CHECK(std::filesystem::is_directory(h.dir / "My First 3D Game 2"));
    CHECK_FALSE(h.ed->start_lesson_project(Lesson::None, h.dir).ok());
    h.frames(2);
}

TEST_CASE("studio export: presets per target are saved, applied and shared with the CLI (ADR-0965)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Preset Game", "Preset Game", "2d").ok());
    h.ed->open_export_dialog();
    h.frames(2);
    CHECK(h.ed->export_presets().empty());
    CHECK_FALSE(h.ed->save_export_preset("  ").ok());

    // A web preset, stored relative to the project.
    h.ed->set_export_target("web");
    h.ed->export_settings().compression_level = 17;
    REQUIRE(h.ed->save_export_preset("Web").ok());
    // A desktop preset with a custom name and folder.
    h.ed->set_export_target("desktop");
    h.ed->export_settings().compression_level = 12;
    h.ed->export_settings().compress_textures = false;
    REQUIRE(h.ed->save_export_preset("Desktop fast").ok());
    REQUIRE(h.ed->export_presets().size() == 2);
    auto on_disk = player::load_export_presets(h.dir / "Preset Game");
    REQUIRE(on_disk);
    REQUIRE(on_disk->size() == 2);
    CHECK((*on_disk)[0].target == "web");
    CHECK((*on_disk)[0].output == "../Preset Game Export");
    CHECK_FALSE((*on_disk)[1].compress_textures);

    // Applying fills the dialog; drawing it with presets does not crash.
    REQUIRE(h.ed->apply_export_preset("Web").ok());
    CHECK(h.ed->export_target() == "web");
    CHECK(h.ed->export_settings().compression_level == 17);
    CHECK(h.ed->active_export_preset() == "Web");
    h.frames(2);
    CHECK_FALSE(h.ed->apply_export_preset("Missing").ok());

    // Saving over a name replaces it; deleting removes it from the file.
    h.ed->set_export_target("desktop");
    REQUIRE(h.ed->save_export_preset("Web").ok());
    CHECK(h.ed->export_presets().size() == 2);
    CHECK(h.ed->export_presets()[0].target == "desktop");
    REQUIRE(h.ed->delete_export_preset("Web").ok());
    on_disk = player::load_export_presets(h.dir / "Preset Game");
    REQUIRE(on_disk);
    CHECK(on_disk->size() == 1);
    CHECK(h.ed->active_export_preset().empty());
    h.ed->request_export_close();
    h.frames(2);
    h.ed->close_project();
}

TEST_CASE("demo timelines open the Export dialog, press Export and close it (ADR-0414)") {
    using gamut::editor::DemoAction;
    auto ok = gamut::editor::parse_demo_script("1 export open\n2 export run\n3 export close\n");
    REQUIRE(ok.ok());
    CHECK(ok.value()[0].kind == DemoAction::Kind::Export);
    CHECK(ok.value()[1].arg == "run");
    const gamut::editor::DemoDirector d(ok.value());
    CHECK(d.target(0) == "toolbar.export");
    CHECK(d.target(1) == "export.run");
    CHECK(d.target(2) == "export.close");
    CHECK_FALSE(gamut::editor::parse_demo_script("1 export now\n").ok());

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->start_lesson_project(gamut::editor::Lesson::First2D, h.dir).ok());
    REQUIRE(h.ed->save_scene().ok());
    h.ed->open_export_dialog();
    h.frames(3);
    h.ed->request_export_run();
    for (int i = 0; i < 600 && !h.ed->exporting() && !h.ed->last_export().has_value() && h.ed->export_error().empty(); ++i) h.frames(1);
    INFO(h.ed->export_error());
    CHECK((h.ed->exporting() || h.ed->last_export().has_value()));
    h.ed->wait_for_export();
    h.frames(2);
    CHECK(h.ed->export_error().empty());
    REQUIRE(h.ed->last_export().has_value());
    CHECK(h.ed->last_export()->files > 0);
    h.ed->request_export_close();
    h.frames(2);
}

TEST_CASE("start screen: sample.json gives samples a beginner summary, tags and order (ADR-0405)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    const sfs::path samples =
        sfs::temp_directory_path() / ("gamut_samples_" + Uuid::generate().to_string().substr(0, 8));
    REQUIRE(project::Project::create(samples / "a_dev", "Alpha Checks", "2d").ok());
    REQUIRE(project::Project::create(samples / "b_game", "Beta Game", "2d").ok());
    REQUIRE(project::Project::create(samples / "c_game", "Gamma Game", "2d").ok());
    { std::ofstream(samples / "a_dev" / "sample.json") << R"({"audience": "developers", "order": 0})"; }
    { std::ofstream(samples / "b_game" / "sample.json") << R"({"order": 2, "tags": ["2D", "Platformer"]})"; }
    { std::ofstream(samples / "c_game" / "README.md") << "# Gamma\n\nWritten for contributors.\n"; }
    { std::ofstream(samples / "c_game" / "sample.json") << R"({"order": 1, "summary": "Collect the gems."})"; }
    Studio s;
    REQUIRE(s.init(samples));
    const auto& list = s.ed->samples();
    REQUIRE(list.size() == 3);
    CHECK(list[0].name == "Gamma Game"); // order 1
    CHECK(list[0].summary == "Collect the gems.");
    CHECK(list[1].name == "Beta Game");
    CHECK(list[1].tags == "2D - Platformer");
    CHECK(list[2].name == "Alpha Checks"); // developer samples go last whatever their order
    CHECK(list[2].for_developers);
    s.ed->set_launcher_page(editor::LauncherPage::Samples);
    s.frames(2);
    std::error_code ec;
    sfs::remove_all(samples, ec);
}

TEST_CASE("studio: Drop to Floor rests the selection on the surface below, as one undo step") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Drop", "Drop", "3d").ok());
    h.ed->new_scene();
    h.frames(1);
    scene::Scene& s = h.ed->edit_scene();
    // A 10x1x10 slab whose top is at y = 0.5, a cube high above it and a second cube above that.
    const scene::Entity floor = h.ed->create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(floor)->position = {0, 0, 0};
    s.world().get<scene::Transform>(floor)->scale = {10, 1, 10};
    const scene::Entity a = h.ed->create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(a)->position = {1, 6, 0};
    const scene::Entity child = h.ed->create_entity(editor::Primitive::Sphere, a);
    s.world().get<scene::Transform>(child)->position = {0, 2, 0};
    const scene::Entity b = h.ed->create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(b)->position = {1, 20, 0};
    s.update_transforms();

    // Nothing selected: nothing happens.
    h.ed->clear_selection();
    CHECK(h.ed->drop_to_floor() == 0);

    // The cube (and its child) settle onto the slab: the cube's bottom (y - 0.5) meets y = 0.5.
    h.ed->select(a);
    CHECK(h.ed->drop_to_floor() == 1);
    CHECK(s.world().get<scene::Transform>(a)->position.y == doctest::Approx(1.0f).epsilon(1e-4));
    CHECK(s.world().get<scene::Transform>(child)->position.y == doctest::Approx(2.0f)); // local, unchanged
    CHECK(h.ed->drop_to_floor() == 0); // already resting

    // The upper cube lands on the child sphere (world y = 3, top at 3.5), the highest surface below it.
    h.ed->select(b);
    CHECK(h.ed->drop_to_floor() == 1);
    CHECK(s.world().get<scene::Transform>(b)->position.y == doctest::Approx(4.0f).epsilon(1e-4));

    // One undo step each.
    h.ed->undo();
    CHECK(s.world().get<scene::Transform>(b)->position.y == doctest::Approx(20.0f));
    h.ed->undo();
    CHECK(s.world().get<scene::Transform>(a)->position.y == doctest::Approx(6.0f));
    h.ed->redo();
    CHECK(s.world().get<scene::Transform>(a)->position.y == doctest::Approx(1.0f).epsilon(1e-4));

    // Nothing below (off the slab's edge, no terrain): stays put.
    s.world().get<scene::Transform>(b)->position = {50, 20, 0};
    s.update_transforms();
    CHECK(h.ed->drop_to_floor() == 0);
    CHECK(s.world().get<scene::Transform>(b)->position.y == doctest::Approx(20.0f));
}

TEST_CASE("studio: camera bookmarks store and recall the view per scene and persist") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    CHECK_FALSE(h.ed->store_camera_bookmark(1)); // no project
    REQUIRE(h.ed->create_project(h.dir / "Marks", "Marks", "3d").ok());
    h.frames(1);
    editor::EditorCamera& cam = h.ed->camera();
    CHECK(h.ed->camera_bookmark_slots().empty());
    CHECK_FALSE(h.ed->recall_camera_bookmark(3));
    CHECK_FALSE(h.ed->store_camera_bookmark(0));
    CHECK_FALSE(h.ed->store_camera_bookmark(10));

    cam.target = {4, 1, -2};
    cam.distance = 7.5f;
    cam.yaw = 1.25f;
    cam.pitch = -0.3f;
    REQUIRE(h.ed->store_camera_bookmark(3));
    cam.target = {0, 0, 0};
    cam.distance = 30.0f;
    cam.yaw = 0.0f;
    REQUIRE(h.ed->store_camera_bookmark(7));
    CHECK(h.ed->camera_bookmark_slots() == std::vector<int>{3, 7});

    REQUIRE(h.ed->recall_camera_bookmark(3));
    CHECK(cam.target.x == doctest::Approx(4.0f));
    CHECK(cam.target.z == doctest::Approx(-2.0f));
    CHECK(cam.distance == doctest::Approx(7.5f));
    CHECK(cam.yaw == doctest::Approx(1.25f));
    CHECK(cam.pitch == doctest::Approx(-0.3f));
    REQUIRE(h.ed->recall_camera_bookmark(7));
    CHECK(cam.distance == doctest::Approx(30.0f));

    // Kept on disk in the project's .gamut folder.
    CHECK(sfs::exists(h.dir / "Marks" / ".gamut" / "camera_bookmarks.json"));
    // Another scene has its own slots.
    h.ed->new_scene();
    CHECK(h.ed->camera_bookmark_slots().empty());
    CHECK_FALSE(h.ed->recall_camera_bookmark(3));
}

TEST_CASE("studio startup: a failed start explains itself in plain language") {
    const Error e = make_error(ErrorCode::DeviceError, "no supported GPU backend");
    const std::string gpu = editor::startup_error_text("gpu", e);
    CHECK(gpu.find("graphics card") != std::string::npos);
    CHECK(gpu.find("no supported GPU backend") != std::string::npos); // the detail stays for reports
#if !defined(__APPLE__)
    CHECK(gpu.find("Vulkan") != std::string::npos);
#endif
    CHECK(editor::startup_error_text("swapchain", e).find("graphics card") != std::string::npos);
    CHECK(editor::startup_error_text("window", e).find("window") != std::string::npos);
    CHECK(editor::startup_error_text("open project", e).find("could not open the project") != std::string::npos);
    CHECK(editor::startup_error_text("editor", e).find("issue tracker") != std::string::npos);
}

TEST_CASE("studio controller editor: edit the robot's .vanim, undo, refuse invalid saves, save reloads the preview (ADR-0488)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "CtrlEdit", "CtrlEdit", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    const std::string path = s.world().get<animation::AnimatorComponent>(robot)->controller;
    REQUIRE_FALSE(path.empty());
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3); // the Edit tab opens the controller
    CHECK(h.ed->animation_edit_tab_drawn());
    REQUIRE(h.ed->edited_controller() != nullptr);
    CHECK(h.ed->edited_controller_path() == path);
    CHECK_FALSE(h.ed->controller_dirty());
    CHECK(h.ed->controller_problem().empty());
    const std::size_t states = h.ed->edited_controller()->states.size();

    // Add a Wave state, a trigger and a transition into it; each is one undo step.
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) { return animation::add_state(c, "Wave", "Idle").ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "add_state"); }).ok());
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) {
        return animation::add_parameter(c, "wave", animation::ParamType::Trigger).ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "add_parameter");
    }).ok());
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) -> Status {
        auto t = animation::add_transition(c, -1, c.find_state("Wave"));
        if (!t) return std::move(t).error();
        return animation::add_condition(c, *t, c.find_parameter("wave"));
    }).ok());
    CHECK(h.ed->controller_dirty());
    CHECK(h.ed->edited_controller()->states.size() == states + 1);
    h.frames(2); // draws the new state, transition and parameter
    const std::size_t transitions = h.ed->edited_controller()->transitions.size();
    CHECK(h.ed->undo_controller_edit());
    CHECK(h.ed->edited_controller()->transitions.size() == transitions - 1);
    CHECK(h.ed->redo_controller_edit());
    CHECK(h.ed->edited_controller()->transitions.size() == transitions);

    // A refused edit leaves the document as it was.
    const animation::Controller before = *h.ed->edited_controller();
    CHECK_FALSE(h.ed->edit_controller([](animation::Controller& c) { return animation::rename_state(c, 0, "Wave"); }).ok());
    CHECK(json::stringify(h.ed->edited_controller()->to_json(), false) == json::stringify(before.to_json(), false));

    // An invalid document is not saved (it would break the Animator).
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) {
        return animation::add_transition(c, -1, 0).ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "add_transition"); // any-state, no condition yet
    }).ok());
    CHECK_FALSE(h.ed->controller_problem().empty());
    h.frames(1);
    CHECK_FALSE(h.ed->save_controller().ok());
    CHECK(h.ed->undo_controller_edit());
    CHECK(h.ed->controller_problem().empty());

    // Save writes the file; the running preview picks the new state up.
    REQUIRE(h.ed->begin_animation_preview(robot));
    REQUIRE(h.ed->save_controller().ok());
    CHECK_FALSE(h.ed->controller_dirty());
    auto text = fs::read_text(h.dir / "CtrlEdit" / "assets" / path, 1u << 20);
    REQUIRE(text);
    auto reparsed = animation::Controller::parse(*text, path);
    REQUIRE(reparsed);
    CHECK((*reparsed)->find_state("Wave") >= 0);
    CHECK((*reparsed)->find_parameter("wave") >= 0);
    REQUIRE(h.ed->animation_previewing());
    REQUIRE(h.ed->fire_animation_trigger(robot, "wave"));
    h.frames(4);
    const auto lines = h.ed->animation_debug_lines(robot);
    REQUIRE_FALSE(lines.empty());
    INFO(lines[0]);
    CHECK(lines[0].find("state Wave") != std::string::npos);
    h.ed->end_animation_preview();
    CHECK_FALSE(h.ed->dirty()); // controller edits are asset edits, not scene edits

    // An Animator without a controller gets a new one from the editor (an undoable scene edit).
    s.world().get<animation::AnimatorComponent>(robot)->controller.clear();
    auto made = h.ed->create_controller(robot);
    REQUIRE(made);
    CHECK(made->starts_with("anim/"));
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->controller == *made);
    CHECK(h.ed->edited_controller_path() == *made);
    CHECK(sfs::exists(h.dir / "CtrlEdit" / "assets" / *made));
    h.ed->undo();
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->controller.empty());
}

TEST_CASE("studio animation: scrub one clip on the selected character and restore it (ADR-0607)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "ClipScrub", "ClipScrub", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    const animation::AnimatorComponent before = *s.world().get<animation::AnimatorComponent>(robot);
    REQUIRE_FALSE(before.controller.empty());
    h.ed->select(robot);
    h.ed->set_show_animation(true);
    CHECK_FALSE(h.ed->begin_clip_scrub(robot, "No Such Clip"));
    CHECK_FALSE(h.ed->animation_previewing());

    REQUIRE(h.ed->begin_clip_scrub(robot, "Walk"));
    CHECK(h.ed->clip_scrubbing());
    auto* live = s.world().get<animation::AnimatorComponent>(robot);
    CHECK(live->controller.empty());
    CHECK(live->clip == "Walk");
    h.frames(2); // the panel draws the scrub controls
    CHECK(live->time == doctest::Approx(0.0f)); // paused

    // Two different times give two different poses of some bone.
    auto pose = [&] {
        std::vector<math::Quat> out;
        s.world().each<scene::Transform>([&](ecs::Entity, const scene::Transform& t) { out.push_back(t.rotation); });
        return out;
    };
    REQUIRE(h.ed->scrub_clip("", 0.1f));
    const auto a0 = pose();
    REQUIRE(h.ed->scrub_clip("", 0.5f));
    const auto a1 = pose();
    CHECK(live->time == doctest::Approx(0.5f));
    REQUIRE(a0.size() == a1.size());
    bool moved = false;
    for (std::size_t i = 0; i < a0.size(); ++i)
        moved = moved || std::abs(a0[i].x - a1[i].x) + std::abs(a0[i].y - a1[i].y) + std::abs(a0[i].z - a1[i].z) > 1e-3f;
    CHECK(moved);
    REQUIRE(h.ed->scrub_clip("", 0.1f));
    const auto a2 = pose();
    bool same = true;
    for (std::size_t i = 0; i < a0.size(); ++i) same = same && std::abs(a0[i].x - a2[i].x) + std::abs(a0[i].w - a2[i].w) < 1e-4f;
    CHECK(same); // scrubbing back gives the same pose

    REQUIRE(h.ed->scrub_clip("", 1e6f)); // clamped to the clip's length
    CHECK(live->time > 0.5f);
    CHECK(live->time < 100.0f);
    CHECK(h.ed->scrub_clip("Idle", 0.0f)); // switch clips
    CHECK(live->clip == "Idle");
    CHECK_FALSE(h.ed->scrub_clip("No Such Clip", 0.0f));
    h.frames(2);

    h.ed->end_animation_preview();
    CHECK_FALSE(h.ed->clip_scrubbing());
    const auto* restored = s.world().get<animation::AnimatorComponent>(robot);
    CHECK(restored->controller == before.controller);
    CHECK(restored->clip == before.clip);
    CHECK_FALSE(h.ed->dirty());
}

TEST_CASE("studio controller editor: the Events section adds, moves and deletes clip markers and saves them (ADR-0579)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "CtrlEvents", "CtrlEvents", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    const std::string path = s.world().get<animation::AnimatorComponent>(robot)->controller;
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3);
    REQUIRE(h.ed->edited_controller() != nullptr);
    const animation::Controller& c0 = *h.ed->edited_controller();
    // The default state's clip (or its first blend point's) gets two events.
    const animation::ControllerState& st = c0.states[static_cast<std::size_t>(c0.default_state)];
    const std::string clip = st.motion == animation::MotionType::Clip ? st.clip : st.points.front().clip;
    REQUIRE_FALSE(clip.empty());
    const std::size_t before = c0.markers.size();
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        return animation::add_marker(c, clip, animation::unique_marker_name(c, clip, "Footstep"), 0.25f).ok() ? Status{}
                                                                                                             : make_error(ErrorCode::InvalidArgument, "add_marker");
    }).ok());
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        return animation::add_marker(c, clip, animation::unique_marker_name(c, clip, "Footstep"), 0.75f).ok() ? Status{}
                                                                                                             : make_error(ErrorCode::InvalidArgument, "add_marker");
    }).ok());
    h.frames(2); // draws the Events strip and list
    CHECK(h.ed->controller_events_drawn() == animation::clip_markers(*h.ed->edited_controller(), clip).size());
    CHECK(h.ed->controller_events_drawn() >= 2);
    CHECK(h.ed->controller_problem().empty());

    // Moving, renaming and deleting are undoable controller edits.
    const std::size_t second = h.ed->edited_controller()->markers.size() - 1;
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        animation::ControllerMarker m = c.markers[second];
        m.name = "Land";
        m.at = 0.9f;
        return animation::set_marker(c, second, m);
    }).ok());
    CHECK(h.ed->edited_controller()->markers[second].name == "Land");
    CHECK(h.ed->undo_controller_edit());
    CHECK(h.ed->edited_controller()->markers[second].name == "Footstep 2");
    CHECK(h.ed->redo_controller_edit());
    CHECK_FALSE(h.ed->edit_controller([&](animation::Controller& c) { return animation::remove_marker(c, 999); }).ok());

    REQUIRE(h.ed->save_controller().ok());
    auto text = fs::read_text(h.dir / "CtrlEvents" / "assets" / path, 1u << 20);
    REQUIRE(text);
    auto reparsed = animation::Controller::parse(*text, path);
    REQUIRE(reparsed);
    REQUIRE((*reparsed)->markers.size() == before + 2);
    bool land = false;
    for (const auto& m : (*reparsed)->markers) land = land || (m.clip == clip && m.name == "Land" && std::abs(m.at - 0.9f) < 1e-4f);
    CHECK(land);
    h.frames(1);
}

TEST_CASE("studio controller editor: layers, the bone-mask picker and layer states (ADR-0489)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "CtrlLayers", "CtrlLayers", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3);
    REQUIRE(h.ed->edited_controller() != nullptr);
    const std::size_t layers = h.ed->edited_controller()->layers.size();

    std::int32_t wave = -1;
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) -> Status {
        auto r = animation::add_layer(c, "Wave");
        if (!r) return std::move(r).error();
        wave = *r;
        return {};
    }).ok());
    REQUIRE(wave == static_cast<std::int32_t>(layers));
    h.ed->select_controller_layer(wave);
    h.frames(2); // layer settings, the layer's states
    CHECK(h.ed->controller_layer() == wave);
    // Mask the right arm, weight the chest, through the same calls the bone rows make.
    const scene::Entity arm = s.find_by_name("UpperArm.R");
    REQUIRE_FALSE(arm.is_null());
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        return animation::set_layer_mask(c, wave, "UpperArm.R", animation::MaskMode::Include);
    }).ok());
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        return animation::set_layer_mask(c, wave, "Chest", animation::MaskMode::Weight, 0.4f);
    }).ok());
    // A state with the Wave clip on the layer, entered by a new trigger.
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) {
        return animation::add_parameter(c, "wave", animation::ParamType::Trigger).ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "param");
    }).ok());
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) {
        return animation::edit_machine(c, wave, [](animation::Controller& m) -> Status {
            auto st = animation::add_state(m, "Waving", "Interact");
            if (!st) return st.error();
            auto t = animation::add_transition(m, -1, *st);
            if (!t) return t.error();
            return animation::add_condition(m, *t, m.find_parameter("wave"));
        });
    }).ok());
    h.frames(2);
    CHECK(h.ed->controller_problem().empty());
    REQUIRE(h.ed->save_controller().ok());

    // The saved layer runs: firing the trigger plays Waving on the layer.
    REQUIRE(h.ed->begin_animation_preview(robot));
    REQUIRE(h.ed->fire_animation_trigger(robot, "wave"));
    h.frames(3);
    animation::AnimationSystem* sys = h.ed->animation_inspected();
    REQUIRE(sys != nullptr);
    const animation::ControllerStatus st = sys->controller_status(s, robot);
    REQUIRE(st.valid);
    REQUIRE(st.layers.size() == layers + 1);
    CHECK(st.layers.back().name == "Wave");
    CHECK(st.layers.back().state == "Waving");
    CHECK(st.layers.back().affected_nodes > 0);
    h.ed->end_animation_preview();

    // Undo walks back through the layer edits; removing the layer returns the picker to Base.
    CHECK(h.ed->undo_controller_edit());
    CHECK(h.ed->edited_controller()->layers.back().machine->find_state("Waving") < 0);
    REQUIRE(h.ed->edit_controller([&](animation::Controller& c) { return animation::remove_layer(c, wave); }).ok());
    h.frames(2);
    CHECK(h.ed->controller_layer() == -1);
    CHECK(h.ed->edited_controller()->layers.size() == layers);
}

TEST_CASE("studio controller graph: drag states, link them with the mouse, positions save (ADR-0492)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "CtrlGraph", "CtrlGraph", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->apply_layout(editor::Layout::Animation);
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3);
    REQUIRE(h.ed->edited_controller() != nullptr);
    // A second state to link to.
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) {
        return animation::add_state(c, "Wave", "Idle").ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "add_state");
    }).ok());
    h.ed->frame_controller_graph(); // Frame All: every node in view
    h.frames(3);
    const auto* c = h.ed->edited_controller();
    const std::int32_t wave = c->find_state("Wave");
    REQUIRE(wave >= 0);
    const auto any = h.ed->controller_graph_node_screen(-1);
    const auto n0 = h.ed->controller_graph_node_screen(0);
    const auto nw = h.ed->controller_graph_node_screen(wave);
    REQUIRE(any);
    REQUIRE(n0);
    REQUIRE(nw);
    CHECK(n0->z == doctest::Approx(animation::kGraphNodeSize.x * h.ed->controller_graph_zoom()));
    CHECK(h.ed->controller_graph_zoom() <= 1.0f);
    CHECK(n0->x != doctest::Approx(nw->x).epsilon(0.001)); // auto layout keeps them apart
    REQUIRE(n0->y + n0->w < 900.0f);                       // on screen

    ImGuiIO& io = ImGui::GetIO();
    const auto click = [&](math::Vec4 r) {
        io.AddMousePosEvent(r.x + r.z * 0.5f, r.y + r.w * 0.5f);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
    };

    // Drag state 0 by (60, 30): it moves and the move is one undo step.
    CHECK_FALSE(c->states[0].graph.has_value());
    const float sx = n0->x + 20.0f, sy = n0->y + 10.0f;
    io.AddMousePosEvent(sx, sy);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    h.frames(1);
    for (int i = 1; i <= 6; ++i) {
        io.AddMousePosEvent(sx + 10.0f * static_cast<float>(i), sy + 5.0f * static_cast<float>(i));
        h.frames(1);
    }
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    h.frames(2);
    c = h.ed->edited_controller();
    REQUIRE(c->states[0].graph.has_value());
    const auto moved = h.ed->controller_graph_node_screen(0);
    REQUIRE(moved);
    CHECK(moved->x - n0->x == doctest::Approx(60.0f).epsilon(0.05));
    CHECK(moved->y - n0->y == doctest::Approx(30.0f).epsilon(0.05));
    CHECK(h.ed->controller_dirty());
    REQUIRE(h.ed->undo_controller_edit());
    CHECK_FALSE(h.ed->edited_controller()->states[0].graph.has_value());
    REQUIRE(h.ed->redo_controller_edit());
    h.frames(2);

    // Link Idle -> Wave: start the link (the context menu's item) and click Wave.
    const std::size_t transitions = h.ed->edited_controller()->transitions.size();
    h.ed->start_controller_link(0);
    CHECK(h.ed->controller_graph_linking());
    h.frames(1);
    click(*h.ed->controller_graph_node_screen(wave));
    CHECK_FALSE(h.ed->controller_graph_linking());
    c = h.ed->edited_controller();
    REQUIRE(c->transitions.size() == transitions + 1);
    CHECK(c->transitions.back().from == 0);
    CHECK(c->transitions.back().to == wave);
    CHECK(h.ed->controller_problem().empty());

    // Clicking Any State as a target is refused and makes nothing.
    h.ed->start_controller_link(wave);
    h.frames(1);
    click(*h.ed->controller_graph_node_screen(-1));
    CHECK(h.ed->edited_controller()->transitions.size() == transitions + 1);
    CHECK_FALSE(h.ed->controller_graph_linking());

    // Any State -> Wave starts with a condition so the controller stays loadable.
    REQUIRE(h.ed->edit_controller([](animation::Controller& x) {
        return animation::add_parameter(x, "wave", animation::ParamType::Trigger).ok() ? Status{} : make_error(ErrorCode::InvalidArgument, "p");
    }).ok());
    REQUIRE(h.ed->link_controller_states(-1, wave).ok());
    c = h.ed->edited_controller();
    CHECK(c->transitions.back().from == -1);
    CHECK_FALSE(c->transitions.back().conditions.empty());
    CHECK(h.ed->controller_problem().empty());
    CHECK_FALSE(h.ed->link_controller_states(0, -1).ok());

    // Save: the positions are written and read back.
    REQUIRE(h.ed->save_controller().ok());
    const std::string path = h.ed->edited_controller_path();
    auto text = fs::read_text(h.dir / "CtrlGraph" / "assets" / path, 1u << 20);
    REQUIRE(text);
    CHECK(text->find("\"graph\"") != std::string::npos);
    auto parsed = animation::Controller::parse(*text, path);
    REQUIRE(parsed);
    CHECK((*parsed)->states[0].graph == h.ed->edited_controller()->states[0].graph);
    // The preview's state is shown as playing in the graph; none without a preview.
    CHECK(h.ed->controller_graph_live_state().empty());
    REQUIRE(h.ed->begin_animation_preview(robot));
    h.frames(3);
    const auto& saved = *h.ed->edited_controller();
    // (Any State -> Wave tests the first trigger or bool, so the preview may already be in Wave.)
    CHECK(saved.find_state(h.ed->controller_graph_live_state()) >= 0);
    h.ed->end_animation_preview();
    h.frames(1);
    CHECK(h.ed->controller_graph_live_state().empty());
    io.AddMousePosEvent(-1000, -1000);
    h.frames(1);
}

TEST_CASE("studio controller graph: box select moves states together, edges pick and delete, grid snap (ADR-0961)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "CtrlBox", "CtrlBox", "3d").ok());
    h.frames(2);
    const scene::Entity robot = h.ed->edit_scene().find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->apply_layout(editor::Layout::Animation);
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3);
    REQUIRE(h.ed->edited_controller() != nullptr);
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) -> Status {
        if (!animation::add_state(c, "Wave", "Idle").ok() || !animation::add_state(c, "Run", "Idle").ok())
            return make_error(ErrorCode::InvalidArgument, "add_state");
        return Status{};
    }).ok());
    const std::int32_t n = static_cast<std::int32_t>(h.ed->edited_controller()->states.size());
    REQUIRE(n >= 3);
    REQUIRE(h.ed->link_controller_states(0, 1).ok());
    h.ed->frame_controller_graph();
    h.frames(3);

    ImGuiIO& io = ImGui::GetIO();
    const auto drag = [&](float x0, float y0, float x1, float y1) {
        io.AddMousePosEvent(x0, y0);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int i = 1; i <= 4; ++i) {
            const float u = static_cast<float>(i) / 4.0f;
            io.AddMousePosEvent(x0 + (x1 - x0) * u, y0 + (y1 - y0) * u);
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(2);
    };

    // A box from the empty canvas around every node picks them all, Any State included.
    float lx = 1e9f, ly = 1e9f, hx = -1e9f, hy = -1e9f;
    for (std::int32_t i = -1; i < n; ++i) {
        const auto r = h.ed->controller_graph_node_screen(i);
        REQUIRE(r);
        lx = std::min(lx, r->x);
        ly = std::min(ly, r->y);
        hx = std::max(hx, r->x + r->z);
        hy = std::max(hy, r->y + r->w);
    }
    drag(lx - 6.0f, ly - 6.0f, hx + 6.0f, hy + 6.0f);
    CHECK(h.ed->controller_graph_selection().size() == static_cast<std::size_t>(n) + 1);

    // Dragging one picked node moves them all by the same amount, as one undo step.
    const auto before0 = *h.ed->controller_graph_node_screen(0), before2 = *h.ed->controller_graph_node_screen(2);
    const auto beforeany = *h.ed->controller_graph_node_screen(-1);
    drag(before2.x + 10.0f, before2.y + 10.0f, before2.x + 50.0f, before2.y + 30.0f);
    const auto after0 = *h.ed->controller_graph_node_screen(0), after2 = *h.ed->controller_graph_node_screen(2);
    const auto afterany = *h.ed->controller_graph_node_screen(-1);
    CHECK(after2.x - before2.x == doctest::Approx(40.0f).epsilon(0.05));
    CHECK(after0.x - before0.x == doctest::Approx(after2.x - before2.x).epsilon(0.01));
    CHECK(after0.y - before0.y == doctest::Approx(after2.y - before2.y).epsilon(0.01));
    CHECK(afterany.x - beforeany.x == doctest::Approx(after2.x - before2.x).epsilon(0.01));
    REQUIRE(h.ed->undo_controller_edit());
    h.frames(2);
    CHECK(h.ed->controller_graph_node_screen(0)->x == doctest::Approx(before0.x));
    CHECK(h.ed->controller_graph_node_screen(2)->x == doctest::Approx(before2.x));

    // A plain click on the empty canvas clears the selection; clicking the Idle -> Wave line picks it.
    drag(lx - 6.0f, ly - 6.0f, lx - 6.0f, ly - 6.0f);
    CHECK(h.ed->controller_graph_selection().empty());
    const auto a = *h.ed->controller_graph_node_screen(0), b = *h.ed->controller_graph_node_screen(1);
    const float ax = a.x + a.z * 0.5f, ay = a.y + a.w * 0.5f, bx = b.x + b.z * 0.5f, by = b.y + b.w * 0.5f;
    const float dx = bx - ax, dy = by - ay, len = std::sqrt(dx * dx + dy * dy);
    REQUIRE(len > 1.0f);
    const float mx = (ax + bx) * 0.5f - dy / len * 5.0f, my = (ay + by) * 0.5f + dx / len * 5.0f;
    drag(mx, my, mx, my);
    const std::int32_t picked = h.ed->controller_graph_selected_transition();
    REQUIRE(picked >= 0);
    const auto& tr = h.ed->edited_controller()->transitions[static_cast<std::size_t>(picked)];
    CHECK(tr.from == 0);
    CHECK(tr.to == 1);
    const std::size_t transitions = h.ed->edited_controller()->transitions.size();
    REQUIRE(h.ed->delete_controller_graph_selection().ok());
    CHECK(h.ed->edited_controller()->transitions.size() == transitions - 1);
    CHECK(h.ed->controller_graph_selected_transition() == -1);

    // Snapping: a dropped node lands on the 20-unit grid.
    h.ed->set_controller_graph_snap(true);
    h.frames(1);
    const auto r1 = *h.ed->controller_graph_node_screen(1);
    drag(r1.x + 8.0f, r1.y + 8.0f, r1.x + 21.0f, r1.y + 15.0f);
    const math::Vec2 p1 = animation::graph_position(*h.ed->edited_controller(), 1);
    CHECK(std::fmod(std::abs(p1.x), 20.0f) == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(std::fmod(std::abs(p1.y), 20.0f) == doctest::Approx(0.0f).epsilon(0.001));
    h.ed->set_controller_graph_snap(false);

    // Deleting a multi-selection removes those states (Any State is skipped); all of them is refused.
    const std::string first = h.ed->edited_controller()->states[0].name;
    h.ed->set_controller_graph_selection({-1, 1, 2});
    REQUIRE(h.ed->delete_controller_graph_selection().ok());
    CHECK(static_cast<std::int32_t>(h.ed->edited_controller()->states.size()) == n - 2);
    CHECK(h.ed->edited_controller()->find_state(first) == 0);
    std::vector<std::int32_t> all;
    for (std::int32_t i = 0; i < n - 2; ++i) all.push_back(i);
    h.ed->set_controller_graph_selection(all);
    CHECK_FALSE(h.ed->delete_controller_graph_selection().ok());
    io.AddMousePosEvent(-1000, -1000);
    h.frames(1);
}

TEST_CASE("studio model import settings: scale, LODs and compression re-import the model in place (ADR-0499)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Models", "Models", "3d").ok());
    h.frames(2);
    const sfs::path fbx = sfs::path(GAMUT_SOURCE_DIR) / "tests" / "data" / "fbx" / "maya_cube_7500_ascii.fbx";
    const auto r = h.ed->import_files({fbx});
    REQUIRE(r.added.size() == 1);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const assets::AssetRecord* rec = h.ed->assets()->find_path(r.added[0]);
    REQUIRE(rec);
    const Uuid model = rec->uuid;
    const auto before = h.ed->model_import_summary(model);
    REQUIRE(before.ok());
    CHECK(before->meshes >= 1);
    CHECK(before->triangles >= 12);
    CHECK(before->cooked_bytes > 0);
    const float edge = std::max({before->size.x, before->size.y, before->size.z});
    REQUIRE(edge > 0.0f);
    MESSAGE("maya cube: " << before->size.x << " x " << before->size.y << " x " << before->size.z << " m, "
                          << before->triangles << " triangles, " << before->lod_levels << " LODs");

    // An instance in the scene keeps drawing across the re-import.
    const auto e = h.ed->instantiate_asset(model);
    CHECK_FALSE(e.is_null());
    h.frames(2);

    // The dialog opens on models only and draws its summary.
    CHECK_FALSE(h.ed->open_model_import_settings(Uuid::generate()));
    REQUIRE(h.ed->open_model_import_settings(model));
    CHECK(h.ed->model_import_settings_open());
    h.frames(2);

    auto s = assets::ModelImportSettings::from_json(rec->settings);
    s.scale *= 0.5f;
    s.lods = 0;
    s.import_lights = false;
    REQUIRE(h.ed->set_model_import_settings(model, s).ok());
    const auto after = h.ed->model_import_summary(model);
    REQUIRE(after.ok());
    CHECK(std::max({after->size.x, after->size.y, after->size.z}) == doctest::Approx(edge * 0.5f).epsilon(0.01));
    CHECK(after->lod_levels == 0);
    CHECK(after->lights == 0);
    {
        const auto meta = fs::read_text(h.ed->project()->assets_dir() / (r.added[0] + ".meta"));
        REQUIRE(meta.ok());
        CHECK(meta->find("\"import_lights\"") != std::string::npos);
        CHECK(meta->find("\"lods\"") != std::string::npos);
    }
    h.frames(2);
    (void)e;

    // Values the importer would clamp are stored clamped; the same settings again change nothing.
    s.max_texture_size = 1u << 30;
    REQUIRE(h.ed->set_model_import_settings(model, s).ok());
    CHECK(h.ed->assets()->find(model)->settings["max_texture_size"].as_int() == 16384);
    REQUIRE(h.ed->set_model_import_settings(model, s).ok());

    // A failing import leaves the .meta at the settings the cooked model was built with.
    const json::Value good = h.ed->assets()->find(model)->settings;
    auto broken = s;
    broken.skeleton_migrations = {"missing.rig2.vrig"};
    CHECK_FALSE(h.ed->set_model_import_settings(model, broken).ok());
    CHECK(h.ed->assets()->find(model)->settings == good);
    const auto kept = h.ed->model_import_summary(model);
    REQUIRE(kept.ok());
    CHECK(kept->size.x == doctest::Approx(after->size.x));

    // Not a model: refused.
    const assets::AssetRecord* other = nullptr;
    for (const auto& a : h.ed->assets()->records())
        if (a.kind != assets::AssetKind::Model) other = &a;
    if (other) CHECK_FALSE(h.ed->set_model_import_settings(other->uuid, s).ok());
    h.frames(2);
}

TEST_CASE("studio model import clip list: file clips, problems and split (ADR-0574)") {
    using editor::Editor;
    Editor::ModelImportSummary imported;
    imported.clip_names = {"Bend", "Lift"};
    imported.clip_durations = {1.0f, 2.0f};
    // No list: the imported clips are the file's.
    auto file = Editor::model_file_clips(imported, {});
    REQUIRE(file.size() == 2);
    CHECK(file[1].name == "Lift");
    CHECK(file[1].duration == doctest::Approx(2.0f));
    // A list renamed Lift whole and cut Bend: Lift's length is known, Bend's is not.
    std::vector<assets::ClipImportSettings> applied = {{"Lift", "Rise", 0.0f, -1.0f, false}, {"Bend", "Half", 0.0f, 0.5f, false}};
    Editor::ModelImportSummary after;
    after.clip_names = {"Rise", "Half"};
    after.clip_durations = {2.0f, 0.5f};
    file = Editor::model_file_clips(after, applied);
    REQUIRE(file.size() == 2);
    CHECK(file[0].name == "Lift");
    CHECK(file[0].duration == doctest::Approx(2.0f));
    CHECK(file[1].name == "Bend");
    CHECK(file[1].duration < 0.0f);

    file = Editor::model_file_clips(imported, {});
    CHECK(Editor::clip_list_problems(applied, file).empty());
    auto bad = applied;
    bad.push_back({"Walk", "", 0.0f, -1.0f, false});            // not in the file
    bad.push_back({"Lift", "Half", 0.0f, 1.0f, false});         // duplicate name
    bad.push_back({"Lift", "Late", 3.0f, -1.0f, false});        // starts after the clip ends
    bad.push_back({"Bend", "Backwards", 0.8f, 0.2f, false});    // inverted
    CHECK(Editor::clip_list_problems(bad, file).size() == 4);

    // Split cuts at the middle and names the second half uniquely.
    std::vector<assets::ClipImportSettings> list = {{"Lift", "Lift", 0.0f, -1.0f, false}};
    REQUIRE(Editor::split_clip_entry(list, 0, file));
    REQUIRE(list.size() == 2);
    CHECK(list[0].end == doctest::Approx(1.0f));
    CHECK(list[1].start == doctest::Approx(1.0f));
    CHECK(list[1].end < 0.0f);
    CHECK(list[1].name == "Lift 2");
    CHECK(Editor::clip_list_problems(list, file).empty());
    CHECK_FALSE(Editor::split_clip_entry(list, 5, file));
    std::vector<assets::ClipImportSettings> unknown = {{"Walk", "", 0.0f, -1.0f, false}};
    CHECK_FALSE(Editor::split_clip_entry(unknown, 0, file)); // its length is not known
}

TEST_CASE("studio asset references: open asset documents follow a rename or folder move (ADR-1279)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Follow", "Follow", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const auto assets_dir = ed.project()->root() / "assets";

    // A data table with unsaved edits is saved, then reopened at its new path.
    const auto table = ed.create_data_table("data/loot");
    REQUIRE(table);
    const std::string old_table = ed.data_table_path();
    const std::size_t row = ed.add_data_table_row();
    REQUIRE(ed.set_data_table_cell(row, 0, "gem").ok());
    REQUIRE(ed.data_table_dirty());
    REQUIRE(ed.rename_asset(*table, "tables/loot.vtable"));
    CHECK(ed.data_table_path() == "tables/loot.vtable");
    CHECK_FALSE(ed.data_table_dirty());
    REQUIRE(ed.data_table());
    CHECK(ed.data_table()->find("gem"));
    REQUIRE(ed.set_data_table_cell(row, 0, "ruby").ok());
    REQUIRE(ed.save_data_table().ok()); // used to fail: the old path was no longer in the project
    CHECK_FALSE(std::filesystem::exists(assets_dir / old_table));
    CHECK(fs::read_text(assets_dir / "tables" / "loot.vtable")->find("ruby") != std::string::npos);

    // A sequence saves to its new file instead of recreating the old one.
    const auto seq = ed.create_sequence("sequences/intro");
    REQUIRE(seq);
    REQUIRE(ed.open_sequence(*seq).ok());
    const auto* rec = ed.assets()->find_path(*seq);
    REQUIRE(rec);
    REQUIRE(ed.rename_asset(rec->uuid, "cinematics/intro.vseq"));
    CHECK(ed.editing_sequence_path() == "cinematics/intro.vseq");
    (void)ed.sequence_add_track(sequencer::TrackType::Event, {}, "Cue");
    REQUIRE(ed.sequence_dirty());
    REQUIRE(ed.save_sequence().ok());
    CHECK_FALSE(std::filesystem::exists(assets_dir / *seq));
    CHECK(std::filesystem::exists(assets_dir / "cinematics" / "intro.vseq"));

    // A curve inside a moved folder follows the folder.
    REQUIRE(ed.create_curve("curves/speed"));
    const std::string old_curve = ed.curve_path();
    REQUIRE(ed.curve_add_key(0, 0.5f));
    REQUIRE(ed.curve_dirty());
    REQUIRE(ed.rename_asset_folder("curves", "tuning/curves"));
    CHECK(ed.curve_path() == "tuning/" + old_curve);
    CHECK_FALSE(ed.curve_dirty());
    REQUIRE(ed.curve_add_key(0, 0.75f));
    REQUIRE(ed.save_curve().ok());
    CHECK_FALSE(std::filesystem::exists(assets_dir / old_curve));
    CHECK(std::filesystem::exists(assets_dir / ("tuning/" + old_curve)));
}

TEST_CASE("studio model import clip list: the dialog applies a split and rename (ADR-0574)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Clips", "Clips", "3d").ok());
    h.frames(2);
    const sfs::path src = h.dir / "column.gltf";
    REQUIRE(assets::export_gltf(test::make_skinned_column(), src).ok());
    const auto r = h.ed->import_files({src});
    REQUIRE(r.added.size() == 1);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const assets::AssetRecord* rec = h.ed->assets()->find_path(r.added[0]);
    REQUIRE(rec);
    const Uuid model = rec->uuid;
    const auto before = h.ed->model_import_summary(model);
    REQUIRE(before.ok());
    REQUIRE(before->clip_names.size() == 2);

    REQUIRE(h.ed->open_model_import_settings(model));
    h.frames(2); // draws the Clips section with no list

    auto s = assets::ModelImportSettings::from_json(rec->settings);
    const auto file = editor::Editor::model_file_clips(*before, s.clips);
    s.clips = {{"Lift", "Rise", 0.0f, -1.0f, false}, {"Bend", "", 0.0f, -1.0f, true}};
    REQUIRE(editor::Editor::split_clip_entry(s.clips, 0, file));
    REQUIRE(h.ed->set_model_import_settings(model, s).ok());
    const auto after = h.ed->model_import_summary(model);
    REQUIRE(after.ok());
    REQUIRE(after->clip_names.size() == 2);
    CHECK(after->clip_names[0] == "Rise");
    CHECK(after->clip_names[1] == "Rise 2");
    CHECK(after->clip_durations[0] == doctest::Approx(1.0f));
    CHECK(after->clip_durations[1] == doctest::Approx(1.0f));
    // The file's clips are still known from the applied list.
    const auto again = editor::Editor::model_file_clips(*after, s.clips);
    CHECK(again.size() == 2);
    REQUIRE(h.ed->open_model_import_settings(model));
    h.frames(2); // draws the list rows

    // A list naming a missing clip fails and keeps the applied settings.
    const json::Value good = h.ed->assets()->find(model)->settings;
    auto broken = s;
    broken.clips.push_back({"Walk", "", 0.0f, -1.0f, false});
    CHECK_FALSE(h.ed->set_model_import_settings(model, broken).ok());
    CHECK(h.ed->assets()->find(model)->settings == good);
    h.frames(2);
}

TEST_CASE("studio model import settings: re-import on the background queue, with failures rolled back (ADR-0575)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Queued", "Queued", "3d").ok());
    h.frames(2);
    const sfs::path src = h.dir / "column.gltf";
    REQUIRE(assets::export_gltf(test::make_skinned_column(), src).ok());
    const auto r = h.ed->import_files({src});
    REQUIRE(r.added.size() == 1);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    REQUIRE(h.ed->import_queue());
    const Uuid model = h.ed->assets()->find_path(r.added[0])->uuid;
    const auto before = h.ed->model_import_summary(model);
    REQUIRE(before.ok());
    const float height = before->size.y;
    REQUIRE(height > 0.0f);
    const auto placed = h.ed->instantiate_asset(model);
    CHECK_FALSE(placed.is_null());

    // Unchanged settings queue nothing.
    auto s = assets::ModelImportSettings::from_json(h.ed->assets()->find(model)->settings);
    REQUIRE(h.ed->queue_model_import_settings(model, s).ok());
    CHECK_FALSE(h.ed->model_settings_pending(model));

    // A change returns at once with the .meta written; the dialog waits and closes on success.
    REQUIRE(h.ed->open_model_import_settings(model));
    s.scale = 2.0f;
    REQUIRE(h.ed->queue_model_import_settings(model, s).ok());
    CHECK(h.ed->assets()->find(model)->settings["scale"].as_number() == doctest::Approx(2.0));
    // Changed again before the first import ends: the newest settings win.
    s.scale = 3.0f;
    REQUIRE(h.ed->queue_model_import_settings(model, s).ok());
    CHECK(h.ed->model_settings_pending(model));
    REQUIRE(h.ed->open_model_import_settings(model)); // reopened: shows the wait
    h.frames(2);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    for (int i = 0; i < 20 && h.ed->model_settings_pending(model); ++i) REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    CHECK_FALSE(h.ed->model_settings_pending(model));
    h.frames(2); // the dialog takes the result and closes
    CHECK_FALSE(h.ed->model_import_settings_open());
    CHECK_FALSE(h.ed->take_model_settings_result(model)); // taken by the dialog
    const auto after = h.ed->model_import_summary(model);
    REQUIRE(after.ok());
    CHECK(after->size.y == doctest::Approx(height * 3.0f).epsilon(0.01));

    // A failing import puts the previous .meta back and reports why.
    const json::Value good = h.ed->assets()->find(model)->settings;
    auto broken = s;
    broken.clips = {{"Walk", "", 0.0f, -1.0f, false}}; // the file has no such clip
    REQUIRE(h.ed->queue_model_import_settings(model, broken).ok());
    CHECK(h.ed->model_settings_pending(model));
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const auto failed = h.ed->take_model_settings_result(model);
    REQUIRE(failed);
    CHECK_FALSE(failed->ok);
    CHECK(failed->error.find("Walk") != std::string::npos);
    CHECK(h.ed->assets()->find(model)->settings == good);
    const auto kept = h.ed->model_import_summary(model);
    REQUIRE(kept.ok());
    CHECK(kept->size.y == doctest::Approx(after->size.y));
    h.frames(2);
}

TEST_CASE("studio model import settings: changes apply to several models, each keeping its clips (ADR-0576)") {
    using editor::Editor;
    assets::ModelImportSettings original, edited, target;
    edited.scale = 0.01f;
    edited.lods = 1;
    target.scale = 5.0f;           // changed: overwritten
    target.import_lights = false;  // not changed in the edit: kept
    target.clips = {{"Bend", "Wave", 0.0f, -1.0f, false}};
    edited.clips = {{"Lift", "", 0.0f, -1.0f, true}}; // per model: never copied
    CHECK(Editor::copy_changed_model_settings(original, edited, target) == 2);
    CHECK(target.scale == doctest::Approx(0.01f));
    CHECK(target.lods == 1);
    CHECK_FALSE(target.import_lights);
    REQUIRE(target.clips.size() == 1);
    CHECK(target.clips[0].name == "Wave");
    CHECK(Editor::copy_changed_model_settings(original, original, target) == 0);

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Many", "Many", "3d").ok());
    h.frames(2);
    const sfs::path a = h.dir / "column_a.gltf", b = h.dir / "column_b.gltf";
    REQUIRE(assets::export_gltf(test::make_skinned_column(), a).ok());
    REQUIRE(assets::export_gltf(test::make_skinned_column(), b).ok());
    const auto r = h.ed->import_files({a, b});
    REQUIRE(r.added.size() == 2);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const Uuid ma = h.ed->assets()->find_path(r.added[0])->uuid;
    const Uuid mb = h.ed->assets()->find_path(r.added[1])->uuid;
    // B has its own clip list.
    auto sb = assets::ModelImportSettings::from_json(h.ed->assets()->find(mb)->settings);
    sb.clips = {{"Bend", "Wave", 0.0f, -1.0f, false}};
    REQUIRE(h.ed->queue_model_import_settings(mb, sb).ok());
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const float height = h.ed->model_import_summary(mb)->size.y;

    // The dialog on A draws the "Also apply to" list.
    REQUIRE(h.ed->open_model_import_settings(ma));
    h.frames(2);
    const auto sa = assets::ModelImportSettings::from_json(h.ed->assets()->find(ma)->settings);
    auto ea = sa;
    ea.scale = 2.0f;
    const std::vector<Uuid> also = {mb, Uuid::generate()}; // an unknown id is skipped
    std::string err;
    CHECK(h.ed->queue_model_import_changes(also, sa, ea, &err) == 1);
    CHECK(err.empty());
    REQUIRE(h.ed->queue_model_import_settings(ma, ea).ok());
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    for (int i = 0; i < 20 && (h.ed->model_settings_pending(ma) || h.ed->model_settings_pending(mb)); ++i)
        REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const auto after_b = h.ed->model_import_summary(mb);
    REQUIRE(after_b.ok());
    CHECK(after_b->size.y == doctest::Approx(height * 2.0f).epsilon(0.01));
    REQUIRE(after_b->clip_names.size() == 2);
    CHECK(std::find(after_b->clip_names.begin(), after_b->clip_names.end(), "Wave") != after_b->clip_names.end());
    CHECK(h.ed->model_import_summary(ma)->size.y == doctest::Approx(after_b->size.y).epsilon(0.01));
    h.frames(2);
}

TEST_CASE("studio prefab mode: open a prefab on its own, save it, and go back to updated instances (ADR-0577)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Stage", "Stage", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene* outer = &ed.edit_scene();
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    ed.rename(ed.create_entity(editor::Primitive::PointLight, lamp), "Bulb");
    const auto asset = ed.create_prefab(lamp);
    REQUIRE(asset);
    const scene::Entity lamp2 = ed.instantiate_prefab(*asset);
    REQUIRE_FALSE(lamp2.is_null());
    const Uuid lamp2_id = outer->uuid(lamp2);
    const std::size_t outer_undo = ed.undo_stack().size();
    REQUIRE(ed.dirty()); // the scene has unsaved edits that prefab mode must keep
    const std::size_t outer_entities = outer->size();

    // Opening shows only the prefab (plus the scene's camera and sun for context).
    REQUIRE(ed.open_prefab(*asset).ok());
    CHECK(ed.editing_prefab());
    CHECK(ed.edited_prefab() == *asset);
    scene::Scene& stage = ed.edit_scene();
    CHECK(&stage != outer);
    const scene::Entity root = ed.prefab_stage_root();
    REQUIRE_FALSE(root.is_null());
    CHECK(stage.world().get<scene::Name>(root)->value == "Lamp");
    CHECK(stage.find(lamp2_id).is_null());
    CHECK(ed.selection() == std::vector<Uuid>{stage.uuid(root)});
    CHECK_FALSE(ed.dirty());
    CHECK(ed.undo_stack().size() == 0);
    h.frames(2); // the stage bar draws

    // Playing, opening another scene and Save As are refused while the prefab is open.
    ed.play();
    CHECK(ed.play_state() == editor::PlayState::Editing);
    CHECK_FALSE(ed.open_scene("scenes/main.vscene").ok());
    CHECK_FALSE(ed.save_scene_as("scenes/other").ok());

    // Edit: add a part under the root (undoable), then Ctrl+S saves the prefab.
    ed.rename(ed.create_entity(editor::Primitive::Sphere, root), "Shade");
    CHECK(ed.dirty());
    ed.undo(); // the rename
    ed.undo(); // the new part
    CHECK(stage.children(root).size() == 1);
    ed.redo();
    ed.redo();
    CHECK(stage.children(root).size() == 2);
    REQUIRE(ed.save_scene().ok()); // saves the prefab in prefab mode
    CHECK_FALSE(ed.dirty());
    {
        const auto prefab = ed.load_prefab(*asset);
        REQUIRE(prefab.ok());
        bool shade = false;
        for (const auto& n : prefab->entities.as_array()) shade = shade || n["name"].as_string() == "Shade";
        CHECK(shade);
    }

    // The root's own Transform is saved too: new instances start from it.
    stage.world().get<scene::Transform>(ed.prefab_stage_root())->scale = {2.0f, 2.0f, 2.0f};
    REQUIRE(ed.save_prefab().ok());
    {
        const auto prefab = ed.load_prefab(*asset);
        REQUIRE(prefab.ok());
        const json::Value& scale = prefab->entities[0]["components"]["Transform"]["scale"];
        REQUIRE(scale.size() == 3);
        CHECK(scale[0].as_number() == doctest::Approx(2.0));
    }

    // An unsaved edit is discarded by Back without saving.
    ed.rename(ed.prefab_stage_root(), "Renamed");
    REQUIRE(ed.close_prefab(false).ok());
    CHECK_FALSE(ed.editing_prefab());
    CHECK(&ed.edit_scene() == outer);
    // The scene's history is back, plus one undoable step that updated its instances.
    REQUIRE(ed.undo_stack().size() == outer_undo + 1);
    CHECK(ed.undo_stack().commands().back().label == "Update prefab instances");
    CHECK(ed.dirty());
    // Both instances now have the Shade; the discarded rename never reached them.
    for (const scene::Entity inst : scene::find_instances(*outer, *asset)) {
        CHECK(outer->children(inst).size() == 2);
        CHECK(outer->world().get<scene::Name>(inst)->value != "Renamed");
    }
    CHECK(outer->size() == outer_entities + 2);
    // A placed instance keeps its own placement when the prefab root's Transform changes.
    REQUIRE_FALSE(outer->find(lamp2_id).is_null());
    CHECK(outer->world().get<scene::Transform>(outer->find(lamp2_id))->scale.x == doctest::Approx(1.0f));
    h.frames(2);

    // Not a prefab: refused; reopening and closing with save works.
    CHECK_FALSE(ed.open_prefab(Uuid::generate()).ok());
    REQUIRE(ed.open_prefab(*asset).ok());
    REQUIRE(ed.close_prefab(true).ok());
    CHECK_FALSE(ed.editing_prefab());
}

TEST_CASE("studio prefab mode: autosave keeps protecting the scene set aside for the prefab (ADR-1277)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "StageAuto", "StageAuto", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    ed.set_autosave_interval(0.5f);
    const std::string scene = ed.scene_path();
    const auto copy = ed.autosave_path(scene);
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    const auto asset = ed.create_prefab(lamp);
    REQUIRE(asset);
    REQUIRE(ed.dirty());
    h.frames(3, 0.25f);
    REQUIRE(std::filesystem::exists(copy)); // the scene's edits are autosaved

    // The prefab has no edits: the scene's copy must stay (it used to be deleted as "stale").
    REQUIRE(ed.open_prefab(*asset).ok());
    REQUIRE_FALSE(ed.dirty());
    h.frames(3, 0.25f);
    CHECK(std::filesystem::exists(copy));
    const auto data = fs::read_text(copy);
    REQUIRE(data);
    CHECK(data->find("Lamp") != std::string::npos);

    // Prefab edits do not replace the scene's copy with the prefab stage.
    (void)ed.create_entity(editor::Primitive::Sphere, ed.prefab_stage_root());
    REQUIRE(ed.dirty());
    h.frames(3, 0.25f);
    CHECK(std::filesystem::exists(copy));
    CHECK_FALSE(std::filesystem::exists(ed.autosave_path(ed.scene_path())));

    // Back in the scene, the copy still matches it and is kept until the scene is saved.
    REQUIRE(ed.close_prefab(false).ok());
    h.frames(3, 0.25f);
    CHECK(std::filesystem::exists(copy));
    REQUIRE(ed.save_scene().ok());
    h.frames(1);
    CHECK_FALSE(std::filesystem::exists(copy));
}

TEST_CASE("studio prefab mode: unsaved prefab edits are autosaved and recovered after a crash (ADR-1428)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "PrefabAuto", "PrefabAuto", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    ed.set_autosave_interval(0.5f);
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    const auto asset = ed.create_prefab(lamp);
    REQUIRE(asset);
    REQUIRE(ed.save_scene().ok());
    REQUIRE(ed.open_prefab(*asset).ok());
    const std::string prefab = ed.scene_path();
    const auto copy = ed.prefab_autosave_path(prefab);
    CHECK(copy.string().find("prefabs") != std::string::npos);
    // "a/b" and "a~b" are different prefabs with different copies (ADR-1430).
    CHECK(ed.prefab_autosave_path("prefabs/a~b.vprefab") != ed.prefab_autosave_path("prefabs/a/b.vprefab"));
    CHECK(ed.prefab_autosave_path("prefabs/a:b.vprefab") != ed.prefab_autosave_path("prefabs/a/b.vprefab"));
    CHECK_FALSE(ed.prefab_recovery_available());

    // No edits: nothing is written.
    h.frames(3, 0.25f);
    CHECK_FALSE(std::filesystem::exists(copy));
    // An edit is autosaved; undoing every edit removes the stale copy.
    (void)ed.create_entity(editor::Primitive::Sphere, ed.prefab_stage_root());
    h.frames(3, 0.25f);
    REQUIRE(std::filesystem::exists(copy));
    CHECK(ed.prefab_autosaves() == std::vector<std::string>{prefab});
    ed.undo();
    REQUIRE_FALSE(ed.dirty());
    h.frames(2, 0.25f);
    CHECK_FALSE(std::filesystem::exists(copy));
    CHECK(ed.prefab_autosaves().empty());

    // A fatal error writes the copy at once, as a crash would leave it.
    const scene::Entity shade = ed.create_entity(editor::Primitive::Sphere, ed.prefab_stage_root());
    ed.rename(shade, "Shade");
    const std::string summary = ed.save_for_fatal_error("test");
    CHECK(summary.find(prefab) != std::string::npos);
    REQUIRE(std::filesystem::exists(copy));
    const auto saved = fs::read_text(copy);
    REQUIRE(saved);
    // Simulate the crash: leave prefab mode without touching the copy, then reopen the prefab.
    REQUIRE(fs::write_text_atomic(h.dir / "keep.vscene", *saved).ok());
    REQUIRE(ed.close_prefab(false).ok());
    CHECK_FALSE(std::filesystem::exists(copy)); // Discard drops it
    std::filesystem::create_directories(copy.parent_path());
    REQUIRE(fs::write_text_atomic(copy, *saved).ok());
    std::filesystem::last_write_time(copy, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));
    REQUIRE(ed.open_prefab(*asset).ok());
    REQUIRE(ed.prefab_recovery_available());
    CHECK(ed.prefab_recovery_path() == prefab);
    h.frames(2); // the Recover Prefab Changes modal draws
    REQUIRE(ed.recover_prefab_autosave().ok());
    CHECK(ed.editing_prefab());
    CHECK(ed.dirty());
    REQUIRE_FALSE(ed.prefab_stage_root().is_null());
    bool found = false;
    for (const scene::Entity c : ed.edit_scene().children(ed.prefab_stage_root()))
        if (const auto* n = ed.edit_scene().world().get<scene::Name>(c); n && n->value == "Shade") found = true;
    CHECK(found);
    CHECK(std::filesystem::exists(copy)); // kept until the prefab is saved
    REQUIRE(ed.save_prefab().ok());
    CHECK_FALSE(std::filesystem::exists(copy));
    REQUIRE(ed.close_prefab(false).ok());

    // A copy older than the prefab file is stale and is removed instead of offered.
    std::filesystem::create_directories(copy.parent_path());
    REQUIRE(fs::write_text_atomic(copy, *saved).ok());
    std::filesystem::last_write_time(copy, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    REQUIRE(ed.open_prefab(*asset).ok());
    CHECK_FALSE(ed.prefab_recovery_available());
    CHECK_FALSE(std::filesystem::exists(copy));
    // Discard from the offer deletes the copy.
    REQUIRE(ed.close_prefab(false).ok());
    REQUIRE(fs::write_text_atomic(copy, *saved).ok());
    std::filesystem::last_write_time(copy, std::filesystem::file_time_type::clock::now() + std::chrono::seconds(5));
    REQUIRE(ed.open_prefab(*asset).ok());
    REQUIRE(ed.prefab_recovery_available());
    ed.discard_prefab_autosave();
    CHECK_FALSE(ed.prefab_recovery_available());
    CHECK_FALSE(std::filesystem::exists(copy));
    REQUIRE(ed.close_prefab(false).ok());
}

TEST_CASE("studio: quit asks about every unsaved document, including the scene set aside for a prefab (ADR-1266)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Unsaved", "Unsaved", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    if (ed.dirty()) REQUIRE(ed.save_scene().ok());
    REQUIRE(ed.unsaved_documents().empty());
    CHECK(ed.request_quit());

    // An asset editor with edits counts, though the scene is clean.
    REQUIRE(ed.create_data_table("data/loot"));
    const std::size_t row = ed.add_data_table_row();
    REQUIRE(ed.set_data_table_cell(row, 0, "gem").ok());
    REQUIRE(ed.data_table_dirty());
    REQUIRE_FALSE(ed.dirty());
    auto unsaved = ed.unsaved_documents();
    REQUIRE(unsaved.size() == 1);
    CHECK(unsaved.front() == "data table data/loot.vtable");
    CHECK_FALSE(ed.request_quit());

    // Scene edits held aside while a clean prefab is open still count.
    const scene::Entity crate = ed.create_entity(editor::Primitive::Cube);
    const auto asset = ed.create_prefab(crate);
    REQUIRE(asset);
    REQUIRE(ed.dirty());
    REQUIRE(ed.open_prefab(*asset).ok());
    REQUIRE_FALSE(ed.dirty()); // the prefab itself is clean
    unsaved = ed.unsaved_documents();
    REQUIRE(unsaved.size() == 2);
    CHECK(unsaved[0].find("set aside while editing the prefab") != std::string::npos);
    CHECK_FALSE(ed.request_quit());
    h.frames(2); // the prompt lists both

    // Save in the prompt writes all of them.
    REQUIRE(ed.save_unsaved_documents().ok());
    CHECK_FALSE(ed.editing_prefab());
    CHECK_FALSE(ed.dirty());
    CHECK_FALSE(ed.data_table_dirty());
    CHECK(ed.unsaved_documents().empty());
    CHECK(ed.request_quit());
}

TEST_CASE("studio: Ctrl+Z and Delete in the Curve, Data Table and Sequencer editors leave the scene alone (ADR-1267)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Focus", "Focus", "3d").ok());
    h.frames(1);
    auto& ed = *h.ed;
    auto& io = ImGui::GetIO();
    // With macOS behaviours ImGui swaps raw Ctrl and Cmd, so the shortcut's Ctrl is Cmd there.
    const ImGuiKey shortcut_mod = io.ConfigMacOSXBehaviors ? ImGuiMod_Super : ImGuiMod_Ctrl;
    const auto press = [&](ImGuiKey key, bool chord) {
        if (chord) io.AddKeyEvent(shortcut_mod, true);
        io.AddKeyEvent(key, true);
        h.frames(1);
        io.AddKeyEvent(key, false);
        if (chord) io.AddKeyEvent(shortcut_mod, false);
        h.frames(1);
    };
    const auto focus = [&](const char* window) {
        ImGuiWindow* win = ImGui::FindWindowByName(window);
        REQUIRE(win);
        ImGui::FocusWindow(win);
        h.frames(1);
    };
    const scene::Entity crate = ed.create_entity(editor::Primitive::Cube);
    const Uuid crate_id = ed.edit_scene().uuid(crate);
    const auto crate_alive = [&] { return !ed.edit_scene().find(crate_id).is_null(); };

    // Data Table: Ctrl+Z undoes the table edit only; Delete does not delete the selected entity.
    REQUIRE(ed.create_data_table("data/focus"));
    const std::size_t rows = ed.data_table()->rows.size();
    (void)ed.add_data_table_row();
    REQUIRE(ed.data_table()->rows.size() == rows + 1);
    h.frames(2);
    ed.select(crate);
    std::size_t scene_steps = ed.undo_stack().position();
    focus("Data Table Editor");
    press(ImGuiKey_Z, true);
    CHECK(ed.data_table()->rows.size() == rows);
    CHECK(ed.undo_stack().position() == scene_steps);
    press(ImGuiKey_Delete, false);
    CHECK(crate_alive());

    // Curve Editor: the same.
    REQUIRE(ed.create_curve("curves/focus"));
    const std::size_t keys = ed.curve()->channels[0].keys.size();
    REQUIRE(ed.curve_add_key(0, 0.5f));
    h.frames(2);
    ed.select(crate);
    scene_steps = ed.undo_stack().position();
    focus("Curve Editor");
    press(ImGuiKey_Z, true);
    CHECK(ed.curve()->channels[0].keys.size() == keys);
    CHECK(ed.undo_stack().position() == scene_steps);
    press(ImGuiKey_Delete, false);
    CHECK(crate_alive());

    // Sequencer: Ctrl+Z goes to the sequence's own history, never the scene's.
    const auto seq = ed.create_sequence("sequences/focus");
    REQUIRE(seq);
    REQUIRE(ed.open_sequence(*seq).ok());
    h.frames(2);
    ed.select(crate);
    scene_steps = ed.undo_stack().position();
    focus("Sequencer");
    press(ImGuiKey_Z, true);
    CHECK(ed.undo_stack().position() == scene_steps);
    press(ImGuiKey_Delete, false);
    CHECK(crate_alive());

    // From the viewport the global shortcuts still act on the scene.
    focus("Viewport");
    ed.select(crate);
    press(ImGuiKey_Delete, false);
    CHECK_FALSE(crate_alive());
}

TEST_CASE("studio: editor-only hide and lock change the viewport, not the scene") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "HideLock", "HideLock", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();

    // A cube in front of the camera: picked at the viewport centre.
    const scene::Entity cube = ed.create_entity(editor::Primitive::Cube);
    REQUIRE_FALSE(cube.is_null());
    // Well away from the template's own objects, so nothing else is under the ray.
    s.world().get<scene::Transform>(cube)->position = {0, 60, 0};
    s.update_transforms();
    ed.select(cube, false);
    ed.frame_selected();
    h.frames(2);
    const math::Vec2 size{800, 600}, centre{400, 300};
    REQUIRE(ed.pick(centre, size) == cube);
    const std::uint32_t drawn = ed.render_stats().submitted;

    // Hide: not drawn, not picked; the component itself is untouched afterwards.
    ed.set_editor_hidden(cube, true);
    CHECK(ed.is_editor_hidden(cube));
    CHECK(ed.editor_hidden_self(cube));
    h.frames(2);
    CHECK(ed.render_stats().submitted < drawn);
    CHECK(s.world().get<scene::MeshRendererComponent>(cube)->visible);
    CHECK(ed.pick(centre, size) != cube);

    // Children inherit the parent's state.
    const scene::Entity child = s.create("Child", cube);
    CHECK(ed.is_editor_hidden(child));
    CHECK_FALSE(ed.editor_hidden_self(child));

    // Show again, then lock: drawn but not pickable or box-selectable.
    ed.select(cube, false);
    ed.toggle_hide_selected(); // all selected are hidden: shows them
    CHECK_FALSE(ed.is_editor_hidden(cube));
    h.frames(2);
    CHECK(ed.render_stats().submitted == drawn);
    CHECK(ed.pick(centre, size) == cube);
    ed.set_editor_locked(cube, true);
    CHECK(ed.pick(centre, size) != cube);
    (void)ed.box_select({0, 0}, size, size);
    for (const Uuid& id : ed.selection()) CHECK(id != s.uuid(cube));

    // Stored per user in .gamut, never in the scene; the scene is no dirtier than the edit made it.
    const auto file = h.dir / "HideLock" / ".gamut" / "scene_visibility.json";
    REQUIRE(sfs::exists(file));
    CHECK(fs::read_text(file).value_or("").find(s.uuid(cube).to_string()) != std::string::npos);
    ed.unlock_all_editor_locked();
    CHECK(ed.pick(centre, size) == cube);
    CHECK(fs::read_text(file).value_or("").find(s.uuid(cube).to_string()) == std::string::npos);

    // Play shows and picks everything as the game does.
    ed.set_editor_hidden(cube, true);
    ed.play();
    h.frames(1);
    CHECK_FALSE(s.world().get<scene::MeshRendererComponent>(cube) == nullptr);
    ed.stop();
    h.frames(1);
    ed.show_all_editor_hidden();
    CHECK_FALSE(ed.is_editor_hidden(cube));
}

TEST_CASE("studio: Preferences window changes and remembers every Studio setting") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Prefs", "Prefs", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    CHECK_FALSE(ed.preferences_open());
    ed.open_preferences();
    h.frames(2); // the window draws with every row
    CHECK(ed.preferences_open());

    ed.set_ui_scale(1.3f);
    ed.set_experience(editor::Experience::Expert);
    ed.set_redraw_mode(editor::RedrawMode::Always);
    ed.set_code_editor_command("kate {file}");
    ed.set_autosave_preference(120.0f);
    CHECK(ed.autosave_interval() == doctest::Approx(120.0f));
    h.frames(1);
    {
        auto text = fs::read_text(ed.preferences_file());
        REQUIRE(text);
        auto doc = json::parse(text.value());
        REQUIRE(doc);
        CHECK(doc.value()["autosave_seconds"].as_float(0) == doctest::Approx(120.0f));
        CHECK(doc.value()["code_editor"].as_string_or("") == "kate {file}");
    }

    // A later session starts with them, even though its options ask for another interval.
    editor::EditorOptions o;
    o.recent_file = h.dir / "recent.json";
    o.default_project_dir = h.dir;
    o.diagnostics_dir = h.dir / "diagnostics";
    o.autosave_seconds = 30.0f;
    h.ed.reset();
    auto e = editor::Editor::create(*gpu().ctx, *h.ui, nullptr, nullptr, o);
    REQUIRE(e);
    h.ed = std::move(e).value();
    h.ed->set_viewport_size_override(320, 180);
    CHECK(h.ed->ui_scale() == doctest::Approx(1.3f));
    CHECK(h.ed->experience() == editor::Experience::Expert);
    CHECK(h.ed->redraw_mode() == editor::RedrawMode::Always);
    CHECK(h.ed->code_editor_command() == "kate {file}");
    CHECK(h.ed->autosave_interval() == doctest::Approx(120.0f));

    // Reset puts every one back and drops the saved interval.
    h.ed->reset_preferences();
    CHECK(h.ed->ui_scale() == doctest::Approx(1.0f));
    CHECK(h.ed->experience() == editor::Experience::Creator);
    CHECK(h.ed->redraw_mode() == editor::RedrawMode::WhenNeeded);
    CHECK(h.ed->code_editor_command().empty());
    CHECK(h.ed->autosave_interval() == doctest::Approx(30.0f));
    auto text = fs::read_text(h.ed->preferences_file());
    REQUIRE(text);
    CHECK(text.value().find("autosave_seconds") == std::string::npos);
}

TEST_CASE("studio: grid size, spacing and snap steps are settings that persist (ADR-0563)") {
    using G = editor::Editor::GridSettings;
    // Clamping: spacing in [0.01, 100], at most kMaxGridCells cells per side, NaN falls back.
    G g = editor::Editor::clamp_grid(G{true, 0.0f, 1e9f, true});
    CHECK(g.spacing == doctest::Approx(0.01f));
    CHECK(g.half_size == doctest::Approx(0.01f * editor::Editor::kMaxGridCells * 0.5f));
    g = editor::Editor::clamp_grid(G{true, std::nanf(""), std::nanf(""), false});
    CHECK(g.spacing == doctest::Approx(1.0f));
    CHECK(g.half_size == doctest::Approx(20.0f));
    g = editor::Editor::clamp_grid(G{true, 5.0f, 1.0f, false});
    CHECK(g.half_size == doctest::Approx(5.0f)); // never smaller than one cell
    // Follow camera: centred on the target rounded to whole cells, on the ground.
    const math::Vec3 c = editor::Editor::grid_center(G{true, 2.0f, 20.0f, true}, {3.1f, 7.0f, -4.9f});
    CHECK(c.x == doctest::Approx(4.0f));
    CHECK(c.y == doctest::Approx(0.0f));
    CHECK(c.z == doctest::Approx(-4.0f));
    // Grid planes (ADR-1208): Auto stands the grid up in the front and side orthographic views.
    using GP = render::SceneRenderer::GridPlane;
    using V = editor::ViewportView;
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Perspective) == GP::XZ);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Top) == GP::XZ);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Front) == GP::XY);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Back) == GP::XY);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Left) == GP::YZ);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Auto, V::Right) == GP::YZ);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Ground, V::Front) == GP::XZ);
    CHECK(editor::Editor::resolve_grid_plane(G::Plane::Side, V::Perspective) == GP::YZ);
    const math::Vec3 cf = editor::Editor::grid_center(G{true, 2.0f, 20.0f, true}, {3.1f, 7.0f, -4.9f}, GP::XY);
    CHECK(cf.x == doctest::Approx(4.0f));
    CHECK(cf.y == doctest::Approx(8.0f));
    CHECK(cf.z == doctest::Approx(0.0f));
    const math::Vec3 cs = editor::Editor::grid_center(G{true, 2.0f, 20.0f, true}, {3.1f, 7.0f, -4.9f}, GP::YZ);
    CHECK(cs.x == doctest::Approx(0.0f));
    CHECK(cs.y == doctest::Approx(8.0f));
    CHECK(cs.z == doctest::Approx(-4.0f));

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Grid", "Grid", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    CHECK(ed.grid_settings().visible);
    CHECK(ed.grid_settings().spacing == doctest::Approx(1.0f));
    CHECK(ed.grid_settings().half_size == doctest::Approx(20.0f));

    ed.set_grid(G{true, 0.25f, 10.0f, true});
    ed.match_snap_to_grid();
    CHECK(ed.gizmo_settings().steps.translate == doctest::Approx(0.25f));
    ed.gizmo_settings().snap = true;
    ed.gizmo_settings().steps.rotate_degrees = 45.0f;
    ed.save_snap_preferences();
    ed.camera().target = {50.0f, 0.0f, -30.0f};
    h.frames(2); // the grid draws around the camera at the new spacing
    ed.camera().view = editor::ViewportView::Front;
    h.frames(1); // Auto: upright on the front plane
    ed.camera().view = editor::ViewportView::Perspective;
    G side{false, 0.25f, 10.0f, true};
    side.plane = G::Plane::Side;
    ed.set_grid(side);
    h.frames(1); // and not at all when hidden
    {
        auto text = fs::read_text(ed.preferences_file());
        REQUIRE(text);
        auto doc = json::parse(text.value());
        REQUIRE(doc);
        CHECK_FALSE(doc.value()["grid"]["visible"].as_bool(true));
        CHECK(doc.value()["grid"]["spacing"].as_float(0) == doctest::Approx(0.25f));
        CHECK(doc.value()["grid"]["plane"].as_string_or("") == "side");
        CHECK(doc.value()["snap"]["enabled"].as_bool(false));
    }

    // A later session starts with the same grid and snap steps.
    editor::EditorOptions o;
    o.recent_file = h.dir / "recent.json";
    o.default_project_dir = h.dir;
    o.diagnostics_dir = h.dir / "diagnostics";
    h.ed.reset();
    auto e = editor::Editor::create(*gpu().ctx, *h.ui, nullptr, nullptr, o);
    REQUIRE(e);
    h.ed = std::move(e).value();
    h.ed->set_viewport_size_override(320, 180);
    CHECK_FALSE(h.ed->grid_settings().visible);
    CHECK(h.ed->grid_settings().spacing == doctest::Approx(0.25f));
    CHECK(h.ed->grid_settings().half_size == doctest::Approx(10.0f));
    CHECK(h.ed->grid_settings().plane == G::Plane::Side);
    CHECK(h.ed->gizmo_settings().snap);
    CHECK(h.ed->gizmo_settings().steps.translate == doctest::Approx(0.25f));
    CHECK(h.ed->gizmo_settings().steps.rotate_degrees == doctest::Approx(45.0f));

    // Reset Preferences puts the default grid and snap back.
    h.ed->reset_preferences();
    CHECK(h.ed->grid_settings().visible);
    CHECK(h.ed->grid_settings().spacing == doctest::Approx(1.0f));
    CHECK_FALSE(h.ed->gizmo_settings().snap);
    CHECK(h.ed->gizmo_settings().steps.translate == doctest::Approx(0.5f));
}

TEST_CASE("studio: Hierarchy search finds objects by component type") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "TypeSearch", "TypeSearch", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity lamp = s.create("Desk Lamp");
    s.world().add<scene::LightComponent>(lamp, scene::LightComponent{});
    const scene::Entity box = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Name>(box)->value = "Desk";
    h.frames(1);

    CHECK(ed.entity_has_component_like(lamp, "light"));
    CHECK_FALSE(ed.entity_has_component_like(box, "light"));
    CHECK(ed.entity_has_component_like(box, "mesh renderer")); // spaced, like the Inspector shows it
    CHECK(ed.entity_has_component_like(box, "MeshRend"));

    ed.set_hierarchy_filter("t:light");
    CHECK(ed.hierarchy_entity_matches(lamp));
    CHECK_FALSE(ed.hierarchy_entity_matches(box));
    h.frames(2);
    const std::size_t lights = ed.hierarchy_matches();
    CHECK(lights >= 1);
    std::size_t expected = 0;
    s.world().each<scene::LightComponent>([&](scene::Entity, const scene::LightComponent&) { ++expected; });
    CHECK(lights == expected); // every light in the scene, nothing else

    ed.set_hierarchy_filter("desk t:light"); // name and type together
    h.frames(2);
    CHECK(ed.hierarchy_matches() == 1);
    ed.set_hierarchy_filter("TYPE:MeshRenderer desk");
    CHECK(ed.hierarchy_entity_matches(box));
    CHECK_FALSE(ed.hierarchy_entity_matches(lamp));
    ed.set_hierarchy_filter("Desk Lamp"); // without a type term the phrase is matched whole
    CHECK(ed.hierarchy_entity_matches(lamp));
    CHECK_FALSE(ed.hierarchy_entity_matches(box));
    ed.set_hierarchy_filter("t:nosuchcomponent");
    h.frames(2);
    CHECK(ed.hierarchy_matches() == 0);
    ed.set_hierarchy_filter("");
}

TEST_CASE("studio: game view sizes letterbox or render a fixed resolution") {
    using editor::fit_game_view, editor::kGameViewSizes;
    // Pure fitting: no GPU needed.
    const auto free = fit_game_view(kGameViewSizes[0], 800, 600);
    CHECK(free.render_w == 800);
    CHECK(free.render_h == 600);
    CHECK(free.x == 0);
    const editor::GameViewSize wide{"16:9", 16, 9, true}, portrait{"9:16", 9, 16, true}, hd{"HD", 1280, 720, false};
    const auto a = fit_game_view(wide, 800, 600); // bars above and below
    CHECK(a.render_w == 800);
    CHECK(a.render_h == 450);
    CHECK(a.y == doctest::Approx(75.0f));
    const auto p = fit_game_view(portrait, 800, 600); // bars left and right
    CHECK(p.render_h == 600);
    CHECK(p.render_w == 337);
    CHECK(p.x == doctest::Approx(231.0f));
    const auto f = fit_game_view(hd, 640, 480); // fixed pixels, shown smaller
    CHECK(f.render_w == 1280);
    CHECK(f.render_h == 720);
    CHECK(f.w == doctest::Approx(640.0f));
    CHECK(f.h == doctest::Approx(360.0f));
    CHECK(f.y == doctest::Approx(60.0f));

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Sizes", "Sizes", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    std::size_t four_three = 0, hd_index = 0;
    for (std::size_t i = 0; i < std::size(kGameViewSizes); ++i) {
        if (std::string_view(kGameViewSizes[i].name).starts_with("4:3")) four_three = i;
        if (kGameViewSizes[i].width == 1280 && kGameViewSizes[i].height == 720) hd_index = i;
    }
    REQUIRE(four_three > 0);
    REQUIRE(hd_index > 0);

    // Edit mode ignores the choice; Play letterboxes the 320 x 180 test viewport to 4:3.
    ed.set_game_view_size(four_three);
    h.frames(2);
    CHECK_FALSE(ed.game_view_sized());
    CHECK(ed.viewport_texture_width() == 320);
    ed.play();
    h.frames(3);
    CHECK(ed.game_view_sized());
    CHECK(ed.viewport_texture_width() == 240);
    CHECK(ed.viewport_texture_height() == 180);
    // A fixed resolution renders exactly that many pixels.
    ed.set_game_view_size(hd_index);
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 1280);
    CHECK(ed.viewport_texture_height() == 720);
    CHECK(ed.render_stats().submitted > 0);
    ed.stop();
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 320);
    CHECK(ed.viewport_texture_height() == 180);

    // Remembered with the preferences.
    auto text = fs::read_text(ed.preferences_file());
    REQUIRE(text);
    CHECK(text.value().find("1280 x 720") != std::string::npos);
}

TEST_CASE("studio: device simulator renders device pixels, turns and passes safe insets to the game UI (ADR-1155)") {
    using editor::kDeviceProfiles, editor::kGameViewSizes;
    // Pure data first: every device entry points at a profile of the same size.
    std::size_t iphone = 0;
    for (std::size_t i = editor::kFirstDeviceGameViewSize; i < std::size(kGameViewSizes); ++i) {
        const auto& g = kGameViewSizes[i];
        REQUIRE(g.device >= 0);
        REQUIRE(static_cast<std::size_t>(g.device) < std::size(kDeviceProfiles));
        const auto& d = kDeviceProfiles[static_cast<std::size_t>(g.device)];
        CHECK(std::string_view(g.name) == d.name);
        CHECK(g.width == d.width);
        CHECK(g.height == d.height);
        CHECK(d.portrait.top + d.portrait.bottom < static_cast<float>(d.height));
        if (std::string_view(g.name) == "iPhone 15 Pro") iphone = i;
    }
    for (std::size_t i = 0; i < editor::kFirstDeviceGameViewSize; ++i) CHECK(kGameViewSizes[i].device < 0);
    REQUIRE(iphone > 0);
    const auto land = editor::oriented_game_view_size(kGameViewSizes[iphone], true);
    CHECK(land.width == 2556);
    CHECK(land.height == 1179);
    CHECK(editor::oriented_game_view_size(kGameViewSizes[9], true).width == 1920); // not a device: unchanged
    CHECK(editor::game_view_safe_insets(kGameViewSizes[iphone], false).top == doctest::Approx(177.0f));
    CHECK(editor::game_view_safe_insets(kGameViewSizes[iphone], true).left == doctest::Approx(177.0f));
    CHECK(editor::game_view_safe_insets(kGameViewSizes[9], false).top == 0.0f);

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Device", "Device", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    ed.set_game_view_size(iphone);
    REQUIRE(ed.game_view_device());
    ed.play();
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 1179);
    CHECK(ed.viewport_texture_height() == 2556);
    auto& scene = ed.active_scene();
    CHECK(gameui::safe_insets(scene).top == doctest::Approx(177.0f));
    CHECK(gameui::safe_area(scene).h == doctest::Approx(2556.0f - 177.0f - 102.0f));
    ed.set_game_view_landscape(true);
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 2556);
    CHECK(ed.viewport_texture_height() == 1179);
    CHECK(gameui::safe_insets(ed.active_scene()).left == doctest::Approx(177.0f));
    ed.set_device_frame_visible(false);
    h.frames(1);
    ed.stop();
    h.frames(3);
    CHECK(gameui::safe_insets(ed.active_scene()) == gameui::SafeInsets{}); // edit mode: no simulated device
    auto text = fs::read_text(ed.preferences_file());
    REQUIRE(text);
    CHECK(text.value().find("iPhone 15 Pro") != std::string::npos);
    CHECK(text.value().find("game_view_landscape") != std::string::npos);
    CHECK(text.value().find("device_frame") != std::string::npos);
}

TEST_CASE("studio: Console command line runs commands and changes console variables") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Cvars", "Cvars", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    ed.set_panel_open(editor::Panel::Console, true);
    h.frames(1); // the Console draws with its command line

    auto r = ed.run_console_line("r.quality low");
    REQUIRE(r.ok());
    CHECK(r.value() == "r.quality = low");
    CHECK(ed.quality() == render::QualityTier::Low);
    CHECK(ed.run_console_line("game.time_scale 0.5").ok());
    CHECK(ed.play_time_scale() == doctest::Approx(0.5f));
    CHECK(ed.run_console_line("editor.ui_scale 1.15").ok());
    CHECK(ed.ui_scale() == doctest::Approx(1.15f));
    CHECK(ed.run_console_line("editor.redraw always; editor.experience expert").ok());
    CHECK(ed.redraw_mode() == editor::RedrawMode::Always);
    CHECK(ed.experience() == editor::Experience::Expert);

    // A menu change shows up in the variable (mirrors are refreshed before each line).
    ed.set_play_time_scale(2.0f);
    CHECK(ed.run_console_line("game.time_scale").value().starts_with("game.time_scale = 2"));
    CHECK_FALSE(ed.run_console_line("game.playing true").ok()); // read-only
    CHECK_FALSE(ed.run_console_line("r.quality insane").ok());
    CHECK(ed.quality() == render::QualityTier::Low);

    CHECK(ed.run_console_line("play").ok());
    h.frames(2);
    CHECK(ed.run_console_line("game.playing").value().starts_with("game.playing = true"));
    CHECK(ed.run_console_line("stats").value().find("draws") != std::string::npos);
    CHECK(ed.run_console_line("stop").ok());
    h.frames(1);
    CHECK(ed.run_console_line("game.playing").value().starts_with("game.playing = false"));

    scene::Scene& s = ed.edit_scene();
    const scene::Entity lamp = s.create("Console Lamp");
    CHECK(ed.run_console_line("select console lamp").ok());
    CHECK(ed.selected() == lamp);
    const auto unknown = ed.run_console_line("r.qualty low");
    REQUIRE_FALSE(unknown.ok());
    CHECK(unknown.error().message.find("did you mean") != std::string::npos);
    CHECK(ed.run_console_line("help game.").value().find("game.time_scale") != std::string::npos);
    CHECK(ed.console_vars().complete("r.q").front() == "r.quality");

    h.frames(1);
    const std::string text = ed.console_text();
    CHECK(text.find("> r.quality low") != std::string::npos);
    CHECK(text.find("r.quality = low") != std::string::npos);
    CHECK(ed.run_console_line("clear").ok());
}

TEST_CASE("studio assets panel: multi-selection with bulk move, delete and import settings (ADR-0589)") {
    using editor::Editor;
    using Sel = Editor::AssetSelect;
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Multi", "Multi", "3d").ok());
    const sfs::path root = h.ed->project()->root();
    sfs::create_directories(root / "assets" / "scripts");
    for (const char* n : {"a", "b", "c", "d"}) std::ofstream(root / "assets" / "scripts" / (std::string(n) + ".luau")) << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    std::vector<Uuid> s;
    for (const char* n : {"a", "b", "c", "d"}) {
        const auto* rec = h.ed->assets()->find_path(std::string("scripts/") + n + ".luau");
        REQUIRE(rec);
        s.push_back(rec->uuid);
    }
    const std::vector<Uuid> rows = s; // the order the panel shows

    // A plain click selects one; Ctrl toggles; Shift selects a range from the last click.
    h.ed->select_asset(s[0], Sel::Replace);
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[0]});
    h.ed->select_asset(s[2], Sel::Toggle);
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[0], s[2]});
    CHECK(h.ed->focused_asset() == s[2]);
    CHECK(h.ed->asset_selected(s[0]));
    CHECK_FALSE(h.ed->asset_selected(s[1]));
    h.ed->select_asset(s[0], Sel::Toggle); // off again; focus stays on a selected asset
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[2]});
    h.ed->select_asset(s[0], Sel::Replace);
    h.ed->select_asset(s[2], Sel::Range, rows);
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[0], s[1], s[2]});
    h.ed->select_asset(s[1], Sel::Range, rows); // a new Shift+click replaces the previous range
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[0], s[1]});
    h.ed->select_asset(s[3], Sel::Toggle);      // Ctrl+click keeps the range
    CHECK(h.ed->selected_assets().size() == 3);
    h.ed->focus_asset(s[2]); // setting only the focus collapses the selection to it
    CHECK(h.ed->selected_assets() == std::vector<Uuid>{s[2]});
    h.ed->select_all_assets(rows);
    CHECK(h.ed->selected_assets().size() == 4);
    h.frames(2); // the panel draws the selection

    // Bulk move keeps the group selected and their IDs.
    std::vector<std::string> errors;
    const std::vector<Uuid> two = {s[0], s[1]};
    h.ed->select_asset(s[0], Sel::Replace);
    h.ed->select_asset(s[1], Sel::Toggle);
    CHECK(h.ed->move_assets_to_folder(two, "logic", &errors) == 2);
    CHECK(errors.empty());
    CHECK(h.ed->assets()->find(s[0])->path == "logic/a.luau");
    CHECK(h.ed->assets()->find(s[1])->path == "logic/b.luau");
    CHECK(h.ed->selected_assets().size() == 2);

    // One confirmation for several; deleting them all clears the selection.
    h.ed->begin_delete_assets(two);
    CHECK(h.ed->pending_asset_deletes().size() == 2);
    h.frames(2); // the Delete Assets dialog draws
    CHECK(h.ed->delete_assets(two, &errors) == 2);
    CHECK(errors.empty());
    CHECK(h.ed->assets()->find(s[0]) == nullptr);
    CHECK(h.ed->selected_assets().empty());
    h.frames(2); // the dialog closes itself once its assets are gone
    CHECK(h.ed->pending_asset_deletes().empty());
    CHECK(h.ed->trash_entries().size() == 2);
    h.ed->begin_delete_assets(std::vector<Uuid>{s[2]}); // a single asset uses the one-asset dialog
    CHECK(h.ed->pending_asset_deletes().empty());

    // Import Settings for the selected models: the focused one opens, the others are ticked.
    const sfs::path ga = h.dir / "col_a.gltf", gb = h.dir / "col_b.gltf";
    REQUIRE(assets::export_gltf(test::make_skinned_column(), ga).ok());
    REQUIRE(assets::export_gltf(test::make_skinned_column(), gb).ok());
    const auto imported = h.ed->import_files({ga, gb});
    REQUIRE(imported.added.size() == 2);
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    const Uuid ma = h.ed->assets()->find_path(imported.added[0])->uuid;
    const Uuid mb = h.ed->assets()->find_path(imported.added[1])->uuid;
    h.ed->select_asset(s[3], Sel::Replace);
    CHECK_FALSE(h.ed->open_model_import_settings_for_selection()); // no model selected
    h.ed->select_asset(ma, Sel::Toggle);
    h.ed->select_asset(mb, Sel::Toggle);
    REQUIRE(h.ed->open_model_import_settings_for_selection());
    CHECK(h.ed->model_import_also() == std::vector<Uuid>{ma});
    h.frames(2);
}

TEST_CASE("assets panel query: l: terms and text (ADR-0591)") {
    const auto q = editor::parse_asset_query("  l:Enemy  boss   label:level-1 room l:bad/one");
    CHECK(q.labels == std::vector<std::string>{"enemy", "level-1"});
    CHECK(q.bad_labels == std::vector<std::string>{"bad/one"});
    CHECK(q.text == "boss room");
    assets::AssetRecord r;
    r.path = "enemies/boss room.prefab";
    r.labels = {"enemy", "level-1"};
    CHECK_FALSE(editor::asset_matches_query(r, q, "Prefab")); // the bad label matches nothing
    CHECK(editor::asset_matches_query(r, editor::parse_asset_query("l:enemy l:level-1 boss room"), "Prefab"));
    CHECK_FALSE(editor::asset_matches_query(r, editor::parse_asset_query("l:enemy l:hero"), "Prefab"));
    CHECK(editor::asset_matches_query(r, editor::parse_asset_query("level"), "Prefab"));   // text finds labels too
    CHECK(editor::asset_matches_query(r, editor::parse_asset_query("PREFAB"), "Prefab"));  // and the type
    CHECK(editor::asset_matches_query(r, editor::parse_asset_query(""), "Prefab"));
}

TEST_CASE("studio assets panel: labels for the selection and saved searches (ADR-0591)") {
    using Sel = editor::Editor::AssetSelect;
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Labels", "Labels", "3d").ok());
    const sfs::path root = h.ed->project()->root();
    sfs::create_directories(root / "assets" / "scripts");
    for (const char* n : {"goblin", "orc", "door"}) std::ofstream(root / "assets" / "scripts" / (std::string(n) + ".luau")) << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    const Uuid goblin = h.ed->assets()->find_path("scripts/goblin.luau")->uuid;
    const Uuid orc = h.ed->assets()->find_path("scripts/orc.luau")->uuid;
    const Uuid door = h.ed->assets()->find_path("scripts/door.luau")->uuid;

    // Label the selection in one go, from the Labels dialog's API.
    h.ed->select_asset(goblin, Sel::Replace);
    h.ed->select_asset(orc, Sel::Toggle);
    const auto sel = h.ed->selected_assets();
    h.ed->begin_edit_asset_labels(sel);
    CHECK(h.ed->asset_labels_targets().size() == 2);
    std::string err;
    CHECK(h.ed->add_asset_label(sel, "Enemy", &err) == 2);
    CHECK(err.empty());
    CHECK(h.ed->add_asset_label(sel, "enemy", &err) == 0); // already there
    CHECK(h.ed->add_asset_label(sel, "no/slash", &err) == 0);
    CHECK(err.find("not a label") != std::string::npos);
    CHECK(h.ed->add_asset_label(std::vector<Uuid>{door}, "level-1") == 1);
    h.frames(2); // the dialog and the #labels in the list draw
    using LabelCounts = std::vector<std::pair<std::string, std::size_t>>;
    CHECK(h.ed->asset_labels() == LabelCounts{{"enemy", 2}, {"level-1", 1}});
    CHECK(h.ed->assets()->find(goblin)->labels == std::vector<std::string>{"enemy"});
    CHECK(h.ed->remove_asset_label(std::vector<Uuid>{orc}, "enemy") == 1);
    CHECK(h.ed->add_asset_label(std::vector<Uuid>{orc}, "enemy") == 1);

    // The search box filters by label.
    h.ed->set_asset_filter("l:enemy");
    CHECK(h.ed->asset_rows() == 2);
    h.ed->set_asset_filter("l:enemy orc");
    CHECK(h.ed->asset_rows() == 1);
    h.ed->set_asset_filter("l:nothing");
    CHECK(h.ed->asset_rows() == 0);
    h.frames(2);

    // Renaming a label changes it on every asset and in the search (ADR-1207).
    h.ed->set_asset_filter("l:enemy orc");
    CHECK(h.ed->rename_asset_label("enemy", "Foe", &err) == 2);
    CHECK(h.ed->asset_labels() == LabelCounts{{"foe", 2}, {"level-1", 1}});
    CHECK(h.ed->asset_filter() == "l:foe orc");
    CHECK(h.ed->asset_rows() == 1);
    CHECK(h.ed->rename_asset_label("level-1", "foe") == 1); // merges into an existing label
    CHECK(h.ed->asset_labels() == LabelCounts{{"foe", 3}});
    err.clear();
    CHECK(h.ed->rename_asset_label("foe", "bad/label", &err) == 0);
    CHECK(err.find("not a label") != std::string::npos);
    CHECK(h.ed->rename_asset_label("foe", "enemy") == 3);
    CHECK(h.ed->remove_asset_label(std::vector<Uuid>{door}, "enemy") == 1);
    CHECK(h.ed->add_asset_label(std::vector<Uuid>{door}, "level-1") == 1);
    CHECK(h.ed->asset_labels() == LabelCounts{{"enemy", 2}, {"level-1", 1}});

    // Saved searches keep the text, type and folder, per project on this computer.
    h.ed->set_asset_filter("l:enemy");
    h.ed->set_asset_kind_filter(assets::AssetKind::Script);
    REQUIRE(h.ed->save_asset_search("Enemies").ok());
    CHECK_FALSE(h.ed->save_asset_search("   ").ok());
    h.ed->set_asset_filter("");
    h.ed->set_asset_kind_filter(std::nullopt);
    CHECK_FALSE(h.ed->save_asset_search("Empty").ok()); // nothing to save
    REQUIRE(h.ed->saved_asset_searches().size() == 1);
    CHECK(h.ed->apply_saved_asset_search("Enemies"));
    CHECK(h.ed->asset_filter() == "l:enemy");
    CHECK(h.ed->asset_kind_filter() == assets::AssetKind::Script);
    CHECK(h.ed->asset_rows() == 2);
    CHECK(sfs::exists(root / ".gamut" / "asset_searches.json"));
    CHECK_FALSE(h.ed->apply_saved_asset_search("Nope"));
    // Renaming a label rewrites the saved searches that name it (ADR-1216).
    CHECK(h.ed->rename_asset_label("enemy", "monster") == 2);
    REQUIRE(h.ed->saved_asset_searches().size() == 1);
    CHECK(h.ed->saved_asset_searches().front().search == "l:monster");
    CHECK(h.ed->rename_asset_label("monster", "enemy") == 2);
    CHECK(h.ed->saved_asset_searches().front().search == "l:enemy");
    REQUIRE(h.ed->delete_saved_asset_search("Enemies").ok());
    CHECK(h.ed->saved_asset_searches().empty());

    // Labels are in the .meta, so they survive a rename and a reopen.
    REQUIRE(h.ed->rename_asset(goblin, "scripts/goblin_king.luau").ok());
    CHECK(h.ed->assets()->find(goblin)->labels == std::vector<std::string>{"enemy"});
    REQUIRE(h.ed->reimport_assets().ok());
    CHECK(h.ed->assets()->find(goblin)->labels == std::vector<std::string>{"enemy"});
    h.ed->set_asset_filter("");
    h.ed->set_asset_kind_filter(std::nullopt);
    h.frames(2);
}

TEST_CASE("studio: Frame Selected frames a character's child meshes, and several selected entities together") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "FrameChildren", "FrameChildren", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    // The template's Player draws nothing itself; its body is the child model.
    const scene::Entity player = s.find_by_name("Player");
    REQUIRE_FALSE(player.is_null());
    REQUIRE_FALSE(s.children(player).empty());
    ed.select(player, false);
    ed.frame_selected();
    const math::Vec3 at = s.world_matrix(player).transform_point({0, 0, 0});
    // Centred on the body (above the feet) and far enough back to show a ~1.8 m character.
    CHECK(ed.camera().target.y > at.y + 0.4f);
    CHECK(ed.camera().distance > 2.4f);

    // Two cubes 20 m apart: both framed, centred between them.
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(a)->position = {-10, 50, 0};
    s.world().get<scene::Transform>(b)->position = {10, 50, 0};
    s.update_transforms();
    ed.select(a, false);
    ed.select(b, true);
    ed.frame_selected();
    CHECK(std::abs(ed.camera().target.x) < 0.01f);
    CHECK(ed.camera().target.y == doctest::Approx(50.0f));
    CHECK(ed.camera().distance > 28.0f);
}

TEST_CASE("studio: orthographic views, camera speed and pilot behave like Unreal's viewport (ADR-0954)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Views", "Views", "3d").ok());
    h.ed->new_scene();
    h.frames(1);
    editor::EditorCamera& cam = h.ed->camera();
    // Orthographic views keep the focus point and remember the perspective orbit distance.
    cam.target = {3, 0, -2};
    cam.distance = 12.0f;
    h.ed->set_viewport_view(editor::ViewportView::Top);
    CHECK(cam.orthographic());
    const render::Camera3D top = cam.camera3d();
    CHECK(top.orthographic());
    const math::Vec3 fwd{-top.view.c[0].z, -top.view.c[1].z, -top.view.c[2].z};
    CHECK(fwd.y == doctest::Approx(-1.0f)); // looking straight down
    cam.distance = 40.0f;                   // zoom out the Top view
    h.ed->set_viewport_view(editor::ViewportView::Front);
    CHECK(cam.distance == doctest::Approx(40.0f)); // ortho zoom shared by the side views
    h.ed->set_viewport_view(editor::ViewportView::Perspective);
    CHECK_FALSE(cam.orthographic());
    CHECK(cam.distance == doctest::Approx(12.0f));
    CHECK(cam.target.x == doctest::Approx(3.0f));
    h.frames(2); // the ortho and perspective paths both render

    // Camera speed steps: 4 is 1x, each step doubles.
    cam.speed = 4;
    CHECK(cam.speed_scale() == doctest::Approx(1.0f));
    cam.speed = 5;
    CHECK(cam.speed_scale() > 1.5f);
    cam.speed = 1;
    CHECK(cam.speed_scale() < 0.5f);

    // Pilot: the viewport looks through the object, flying moves it, Eject restores the camera
    // and the whole session undoes in one step.
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity lamp = h.ed->create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(lamp)->position = {0, 2, 5};
    s.update_transforms();
    h.ed->select(lamp);
    cam.target = {9, 9, 9};
    cam.distance = 6.0f;
    h.ed->pilot(lamp);
    REQUIRE(h.ed->piloting());
    const render::Camera3D through = cam.camera3d();
    const math::Vec3 eye = math::inverse(through.view).transform_point({});
    CHECK(eye.x == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(eye.y == doctest::Approx(2.0f).epsilon(1e-3));
    CHECK(eye.z == doctest::Approx(5.0f).epsilon(1e-3));
    cam.target = cam.target + math::Vec3{1, 0, 0}; // fly one metre along +X
    h.frames(1);
    CHECK(s.world().get<scene::Transform>(lamp)->position.x == doctest::Approx(1.0f).epsilon(1e-3));
    cam.yaw += 0.5f; // then turn (this orbits the focus point, so the object moves too)
    h.frames(1);
    // The object faces where the camera looks.
    const math::Mat4 lw = s.world_matrix(lamp);
    const math::Vec3 lf = math::normalize(lw.transform_point({0, 0, -1}) - lw.transform_point({}));
    const render::Camera3D now = cam.camera3d();
    const math::Vec3 cf{-now.view.c[0].z, -now.view.c[1].z, -now.view.c[2].z};
    CHECK(math::dot(lf, cf) == doctest::Approx(1.0f).epsilon(1e-3));
    h.ed->eject_pilot();
    CHECK_FALSE(h.ed->piloting());
    CHECK(cam.target.x == doctest::Approx(9.0f)); // the editor camera is back
    h.ed->undo();
    CHECK(h.ed->edit_scene().world().get<scene::Transform>(h.ed->edit_scene().find(s.uuid(lamp)))->position.x ==
          doctest::Approx(0.0f));
}

TEST_CASE("studio scripts: the in-Studio Script Editor edits, checks, saves and hot-reloads (ADR-0978)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path proj = h.dir / "Edit";
    REQUIRE(h.ed->create_project(proj, "Edit", "3d").ok());
    h.frames(2);
    int external = 0;
    h.ed->set_code_editor_launcher([&](const std::vector<std::string>&, const fs::Path&) {
        ++external;
        return Status{};
    });
    CHECK(std::string_view(editor::panel_title(editor::Panel::ScriptEditor)) == "Script Editor");
    CHECK(editor::Editor::script_editor_supports("scripts/a.luau"));
    CHECK(editor::Editor::script_editor_supports("shaders/x.vshader"));
    CHECK_FALSE(editor::Editor::script_editor_supports("models/hero.glb"));

    auto made = h.ed->create_script("gameplay/door");
    REQUIRE(made);
    // A Console line opens in the Script Editor at its line (the default preference).
    REQUIRE(h.ed->studio_script_editor());
    CHECK(h.ed->open_source_location("[script] gameplay/door.luau:6: attempt to call a nil value"));
    CHECK(external == 0);
    REQUIRE(h.ed->open_scripts() == std::vector<std::string>{"gameplay/door.luau"});
    CHECK(h.ed->active_script() == "gameplay/door.luau");
    CHECK(h.ed->panel_open(editor::Panel::ScriptEditor));
    CHECK(h.ed->script_cursor("gameplay/door.luau").first == 6);
    CHECK_FALSE(h.ed->script_modified("gameplay/door.luau"));
    CHECK(h.ed->script_analysis("gameplay/door.luau").diagnostics.empty());
    h.frames(2); // draws the editor with its tab

    // Typing a mistake: errors and warnings appear before saving.
    const std::string broken = "local Door = {}\nfunction Door:updtae(dt)\n    local e = scene.fnd(\"Key\"\n    return e\nend\nreturn Door\n";
    REQUIRE(h.ed->set_script_text("gameplay/door.luau", broken).ok());
    CHECK(h.ed->script_modified("gameplay/door.luau"));
    CHECK(h.ed->modified_script_count() == 1);
    auto a = h.ed->script_analysis("gameplay/door.luau");
    CHECK(a.error_count() >= 1);
    const std::string fixed = "local Door = {}\nfunction Door:updtae(dt)\n    local e = scene.fnd(\"Key\")\n    return e, dt\nend\nreturn Door\n";
    REQUIRE(h.ed->set_script_text("gameplay/door.luau", fixed).ok());
    a = h.ed->script_analysis("gameplay/door.luau");
    CHECK(a.error_count() == 0);
    CHECK(a.warning_count() == 2); // updtae, scene.fnd
    h.frames(2);

    // Closing with edits is refused; saving writes the file and clears the mark.
    CHECK_FALSE(h.ed->close_script("gameplay/door.luau").ok());
    REQUIRE(h.ed->save_script("gameplay/door.luau").ok());
    CHECK_FALSE(h.ed->script_modified("gameplay/door.luau"));
    CHECK(*fs::read_text(proj / "assets/gameplay/door.luau") == fixed);

    // A change on disk follows into an unmodified tab; with edits, the tab asks.
    {
        std::ofstream f(proj / "assets/gameplay/door.luau", std::ios::binary | std::ios::trunc);
        f << "return {}\n";
    }
    sfs::last_write_time(proj / "assets/gameplay/door.luau", sfs::file_time_type::clock::now() + std::chrono::seconds(2));
    h.ed->poll_script_files();
    CHECK(h.ed->script_text("gameplay/door.luau") == "return {}\n");
    REQUIRE(h.ed->set_script_text("gameplay/door.luau", "return { mine = true }\n").ok());
    {
        std::ofstream f(proj / "assets/gameplay/door.luau", std::ios::binary | std::ios::trunc);
        f << "return { theirs = true }\n";
    }
    sfs::last_write_time(proj / "assets/gameplay/door.luau", sfs::file_time_type::clock::now() + std::chrono::seconds(4));
    h.ed->poll_script_files();
    CHECK(h.ed->script_changed_on_disk("gameplay/door.luau"));
    CHECK(h.ed->script_text("gameplay/door.luau") == "return { mine = true }\n");
    h.frames(1); // the reload bar
    REQUIRE(h.ed->revert_script("gameplay/door.luau").ok());
    CHECK(h.ed->script_text("gameplay/door.luau") == "return { theirs = true }\n");
    CHECK_FALSE(h.ed->script_changed_on_disk("gameplay/door.luau"));

    // Quit asks while a script has unsaved edits.
    REQUIRE(h.ed->set_script_text("gameplay/door.luau", "return 1\n").ok());
    CHECK_FALSE(h.ed->request_quit());
    REQUIRE(h.ed->save_all_scripts().ok());
    CHECK(h.ed->modified_script_count() == 0);

    // Shaders open too; binary files and files outside the project do not.
    CHECK_FALSE(h.ed->edit_in_studio("../../etc/passwd").ok());
    REQUIRE(h.ed->close_script("gameplay/door.luau").ok());
    CHECK(h.ed->open_scripts().empty());

    // With the preference off, scripts go to the external editor.
    h.ed->set_studio_script_editor(false);
    REQUIRE(h.ed->open_script("gameplay/door.luau", 2).ok());
    CHECK(external == 1);
    CHECK(h.ed->open_scripts().empty());
    h.ed->set_studio_script_editor(true);
}

namespace {
// A stand-in for RenderDoc's API table: records what Studio asks for (ADR-0979).
struct FakeRenderDoc {
    int triggers = 0;
    std::uint32_t multi = 0;
    std::string path_template;
    std::vector<std::string> files;
    std::string opened;
};
FakeRenderDoc g_rd;
void RENDERDOC_CC rd_version(int* a, int* b, int* c) { *a = 1, *b = 6, *c = 0; }
void RENDERDOC_CC rd_trigger() { ++g_rd.triggers; }
void RENDERDOC_CC rd_multi(uint32_t n) { g_rd.multi = n; }
void RENDERDOC_CC rd_set_template(const char* t) { g_rd.path_template = t; }
const char* RENDERDOC_CC rd_get_template() { return g_rd.path_template.c_str(); }
uint32_t RENDERDOC_CC rd_count() { return static_cast<uint32_t>(g_rd.files.size()); }
uint32_t RENDERDOC_CC rd_capture(uint32_t i, char* name, uint32_t* len, uint64_t* when) {
    if (i >= g_rd.files.size()) return 0;
    if (len) *len = static_cast<uint32_t>(g_rd.files[i].size() + 1);
    if (name) std::memcpy(name, g_rd.files[i].c_str(), g_rd.files[i].size() + 1);
    if (when) *when = 0;
    return 1;
}
uint32_t RENDERDOC_CC rd_connected() { return 0; }
uint32_t RENDERDOC_CC rd_launch(uint32_t, const char* cmd) {
    g_rd.opened = cmd ? cmd : "";
    return 1;
}
void RENDERDOC_CC rd_mask(uint32_t, uint32_t) {}
} // namespace

TEST_CASE("studio debugging: one-click RenderDoc capture from the Frame Debugger and the Console (ADR-0979)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path proj = h.dir / "Capture";
    REQUIRE(h.ed->create_project(proj, "Capture Test", "3d").ok());
    h.frames(2);

    // Without RenderDoc: the buttons and the command explain how to get it.
    h.ed->set_gpu_capture(nullptr);
    CHECK_FALSE(h.ed->gpu_capture_available());
    CHECK(h.ed->gpu_capture_status().find("Load RenderDoc") != std::string::npos);
    CHECK(h.ed->capture_gpu_frame().error().code == ErrorCode::Unsupported);
    CHECK_FALSE(h.ed->run_console_line("gpu_capture"));
    h.ed->show_panel(editor::Panel::FrameDebugger);
    h.frames(2);

    // The preference is saved and read back before an Editor exists (main.cpp does that).
    CHECK_FALSE(editor::Editor::renderdoc_preference(h.ed->preferences_file()));
    h.ed->set_load_renderdoc_at_startup(true);
    CHECK(editor::Editor::renderdoc_preference(h.ed->preferences_file()));
    h.ed->set_load_renderdoc_at_startup(false);
    CHECK_FALSE(editor::Editor::renderdoc_preference(h.ed->preferences_file()));

    g_rd = FakeRenderDoc{};
    RENDERDOC_API_1_6_0 table{};
    table.GetAPIVersion = rd_version;
    table.TriggerCapture = rd_trigger;
    table.TriggerMultiFrameCapture = rd_multi;
    table.SetCaptureFilePathTemplate = rd_set_template;
    table.GetCaptureFilePathTemplate = rd_get_template;
    table.GetNumCaptures = rd_count;
    table.GetCapture = rd_capture;
    table.IsTargetControlConnected = rd_connected;
    table.LaunchReplayUI = rd_launch;
    table.MaskOverlayBits = rd_mask;
    h.ed->set_gpu_capture(std::make_shared<platform::GpuCapture>(platform::GpuCapture::from_api_table(&table)));
    REQUIRE(h.ed->gpu_capture_available());
    CHECK(h.ed->open_gpu_capture().error().code == ErrorCode::NotFound);

    // Capture: files go to <project>/.gamut/captures/<project name>, and Studio keeps drawing
    // until RenderDoc reports the file.
    REQUIRE(h.ed->capture_gpu_frame());
    CHECK(g_rd.triggers == 1);
    CHECK(sfs::is_directory(proj / ".gamut" / "captures"));
    CHECK(g_rd.path_template == (proj / ".gamut" / "captures" / "Capture_Test").string());
    CHECK(std::string(h.ed->continuous_frame_reason() ? h.ed->continuous_frame_reason() : "") == "GPU capture");
    g_rd.files.push_back(g_rd.path_template + "_frame42.rdc");
    h.frames(2);
    {
        const char* why = h.ed->continuous_frame_reason(); // other work (an open panel) may keep drawing
        CHECK(std::string(why ? why : "") != "GPU capture");
    }
    REQUIRE(h.ed->gpu_captures().size() == 1);
    REQUIRE(h.ed->open_gpu_capture());
    CHECK(g_rd.opened == "\"" + g_rd.files[0] + "\"");

    // The Console command takes a frame count, or "open".
    auto r = h.ed->run_console_line("gpu_capture 3");
    REQUIRE(r);
    CHECK(g_rd.multi == 3u);
    CHECK(r->find("3 frames") != std::string::npos);
    CHECK_FALSE(h.ed->run_console_line("gpu_capture lots"));
    g_rd.opened.clear();
    REQUIRE(h.ed->run_console_line("gpu_capture open"));
    CHECK_FALSE(g_rd.opened.empty());
    h.frames(2); // the Frame Debugger draws its RenderDoc bar with a connected capture
    h.ed->set_gpu_capture(nullptr);
}

TEST_CASE("studio controller graph: copy, paste and duplicate states (ADR-0985)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "CtrlCopy", "CtrlCopy", "3d").ok());
    h.frames(2);
    const scene::Entity robot = h.ed->edit_scene().find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    h.ed->apply_layout(editor::Layout::Animation);
    h.ed->select(robot);
    h.ed->show_animation_tab(true);
    h.frames(3);
    REQUIRE(h.ed->edited_controller() != nullptr);
    REQUIRE(h.ed->edit_controller([](animation::Controller& c) -> Status {
        auto a = animation::add_state(c, "Wave", "Idle");
        auto b = animation::add_state(c, "Bow", "Idle");
        if (!a || !b) return make_error(ErrorCode::InvalidArgument, "add_state");
        auto t = animation::add_transition(c, *a, *b, 0.3f);
        if (!t) return std::move(t).error();
        return Status{};
    }).ok());
    const animation::Controller* c = h.ed->edited_controller();
    const std::int32_t wave = c->find_state("Wave"), bow = c->find_state("Bow");
    const std::size_t states = c->states.size(), transitions = c->transitions.size();

    // Duplicate (Ctrl+D) copies both states and the transition between them, as one undo step.
    h.ed->set_controller_graph_selection({-1, wave, bow}); // Any State is not copied
    REQUIRE(h.ed->duplicate_controller_graph_selection().ok());
    c = h.ed->edited_controller();
    CHECK(c->states.size() == states + 2);
    CHECK(c->transitions.size() == transitions + 1);
    CHECK(c->find_state("Wave 2") >= 0);
    CHECK(c->find_state("Bow 2") >= 0);
    CHECK(h.ed->controller_graph_selection().size() == 2);
    const math::Vec2 w0 = animation::graph_position(*c, wave), w2 = animation::graph_position(*c, c->find_state("Wave 2"));
    CHECK(w2.x - w0.x == doctest::Approx(40.0f));
    REQUIRE(h.ed->undo_controller_edit());
    h.frames(1);
    CHECK(h.ed->edited_controller()->states.size() == states);

    // Copy, then Ctrl+V over the graph pastes at the mouse.
    h.ed->set_controller_graph_selection({wave});
    REQUIRE(h.ed->copy_controller_graph_selection().ok());
    CHECK(h.ed->controller_clipboard_states() == 1);
    h.frames(1);
    const auto node = h.ed->controller_graph_node_screen(wave);
    REQUIRE(node);
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(node->x + node->z * 0.5f, node->y + node->w + 24.0f);
    h.frames(1);
    // With macOS behaviours ImGui swaps raw Ctrl and Cmd, so the shortcut's Ctrl is Cmd there.
    const ImGuiKey shortcut_mod = io.ConfigMacOSXBehaviors ? ImGuiMod_Super : ImGuiMod_Ctrl;
    const ImGuiKey shortcut_key = io.ConfigMacOSXBehaviors ? ImGuiKey_LeftSuper : ImGuiKey_LeftCtrl;
    io.AddKeyEvent(shortcut_mod, true);
    io.AddKeyEvent(shortcut_key, true);
    h.frames(1);
    io.AddKeyEvent(ImGuiKey_V, true);
    h.frames(1);
    io.AddKeyEvent(ImGuiKey_V, false);
    io.AddKeyEvent(shortcut_key, false);
    io.AddKeyEvent(shortcut_mod, false);
    h.frames(1);
    CHECK(h.ed->edited_controller()->states.size() == states + 1);
    CHECK(h.ed->edited_controller()->find_state("Wave 2") >= 0);
    io.AddMousePosEvent(-1000, -1000);
    h.frames(1);
}

TEST_CASE("studio animation: Clip Keys adds bone key layers that a re-import bakes (ADR-1070)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "ClipKeys", "ClipKeys", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    CHECK_FALSE(h.ed->clip_keys_view(scene::Entity{}).problem.empty());
    auto v = h.ed->clip_keys_view(robot);
    INFO(v.problem);
    REQUIRE(v.problem.empty());
    REQUIRE_FALSE(v.clips.empty());
    REQUIRE_FALSE(v.bones.empty());
    const std::string clip = v.clips[0], bone = v.bones[0];
    const float duration = v.durations[0];
    REQUIRE(duration > 0.0f);
    const std::size_t clips_before = v.clips.size();
    CHECK(h.ed->clip_layer(robot, clip, bone) == nullptr);
    // Bad keys are refused; good ones collect as pending changes.
    CHECK_FALSE(h.ed->set_clip_key(robot, clip, "NoSuchBone", {0.0f, {}, {}}).ok());
    CHECK_FALSE(h.ed->set_clip_key(robot, "NoSuchClip", bone, {0.0f, {}, {}}).ok());
    CHECK_FALSE(h.ed->set_clip_key(robot, clip, bone, {duration + 1.0f, {}, {}}).ok());
    REQUIRE(h.ed->set_clip_key(robot, clip, bone, {0.0f, {}, {}}).ok());
    REQUIRE(h.ed->set_clip_key(robot, clip, bone, {duration * 0.5f, {0.0f, 0.1f, 0.0f}, {0.0f, 30.0f, 0.0f}}).ok());
    CHECK(h.ed->clip_keys_dirty());
    const auto* layer = h.ed->clip_layer(robot, clip, bone);
    REQUIRE(layer != nullptr);
    CHECK(layer->keys.size() == 2);
    h.ed->set_show_animation(true);
    h.ed->select(robot);
    h.frames(2); // the section draws
    // Apply writes the clip list and re-imports with the layer baked in.
    REQUIRE(h.ed->apply_clip_keys().ok());
    CHECK_FALSE(h.ed->clip_keys_dirty());
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    h.frames(2);
    const auto saved = assets::ModelImportSettings::from_json(h.ed->assets()->find(v.model)->settings);
    REQUIRE_FALSE(saved.clips.empty());
    bool found = false;
    for (const auto& c : saved.clips)
        if ((c.name.empty() ? c.source : c.name) == clip) found = !c.layers.empty() && c.layers[0].bone == bone;
    CHECK(found);
    v = h.ed->clip_keys_view(robot);
    CHECK(v.clips.size() == clips_before); // listing the clips kept every one of them
    CHECK(h.ed->clip_bone_key_times(robot, clip, bone).size() >= 2);
    layer = h.ed->clip_layer(robot, clip, bone);
    REQUIRE(layer != nullptr);
    CHECK(layer->keys.size() == 2);
    // Removing keys is pending until applied; Discard drops it.
    REQUIRE(h.ed->remove_clip_key(robot, clip, bone, 0.0f).ok());
    CHECK(h.ed->clip_layer(robot, clip, bone)->keys.size() == 1);
    CHECK_FALSE(h.ed->remove_clip_key(robot, clip, bone, 0.0f).ok());
    h.ed->discard_clip_keys();
    CHECK(h.ed->clip_layer(robot, clip, bone)->keys.size() == 2);
}

TEST_CASE("studio animation: the Retargeting section maps a clip source's bones with an undoable bone map (ADR-1067)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Retarget", "Retarget", "3d").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity robot = s.find_by_name("Robot");
    REQUIRE_FALSE(robot.is_null());
    const Uuid model = s.world().get<animation::AnimatorComponent>(robot)->model;
    REQUIRE_FALSE(model.is_nil());
    CHECK_FALSE(h.ed->retarget_view(robot).problem.empty()); // no clip source yet
    CHECK_FALSE(h.ed->set_clip_source(robot, Uuid::generate()).ok()); // not a model asset

    // The robot borrowing its own clips maps every bone by name.
    REQUIRE(h.ed->set_clip_source(robot, model).ok());
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->clip_source == model);
    auto v = h.ed->retarget_view(robot);
    INFO(v.problem);
    REQUIRE(v.problem.empty());
    REQUIRE(v.target.size() >= 2);
    CHECK(v.mapped == v.target.size());
    CHECK(v.new_clips == 0);
    CHECK(std::ranges::none_of(v.fixed, [](std::uint8_t f) { return f != 0; }));

    // Unmap one bone, then drive a second from the first's source bone; each is one undo step.
    const std::string a = v.target[0], b = v.target[1];
    REQUIRE(h.ed->set_retarget_bone(robot, a, "-").ok());
    v = h.ed->retarget_view(robot);
    CHECK(v.mapped == v.target.size() - 1);
    CHECK(v.map[0] == -1);
    CHECK(v.fixed[0] == 1);
    REQUIRE(h.ed->set_retarget_bone(robot, b, a).ok());
    v = h.ed->retarget_view(robot);
    CHECK(v.source[static_cast<std::size_t>(v.map[1])] == a);
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->bone_map == a + "=-; " + b + "=" + a);
    CHECK_FALSE(h.ed->set_retarget_bone(robot, "x=y", "z").ok());
    h.ed->set_show_animation(true);
    h.ed->select(robot);
    h.frames(2); // the section draws
    h.ed->undo();
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->bone_map == a + "=-");
    REQUIRE(h.ed->clear_retarget_bone_map(robot).ok());
    CHECK(h.ed->retarget_view(robot).mapped == v.target.size());
    h.ed->undo();
    h.ed->undo();
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->bone_map.empty());
    h.ed->undo();
    CHECK(s.world().get<animation::AnimatorComponent>(robot)->clip_source.is_nil());
}

TEST_CASE("studio workspace: the Window menu lists every panel exactly once") {
    std::vector<int> seen(static_cast<std::size_t>(editor::Panel::Count), 0);
    for (const auto& g : editor::Editor::window_menu_groups())
        for (const editor::Panel p : g.panels) ++seen[static_cast<std::size_t>(p)];
    for (std::size_t i = 0; i < seen.size(); ++i) {
        INFO("panel " << editor::panel_title(static_cast<editor::Panel>(i)));
        CHECK(seen[i] == 1);
    }
}

TEST_CASE("studio find in files: search the project, open a match, replace in all files (ADR-1144)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path proj = h.dir / "Find";
    REQUIRE(h.ed->create_project(proj, "Find", "3d").ok());
    h.frames(2);
    CHECK(std::string_view(editor::panel_title(editor::Panel::FindInFiles)) == "Find in Files");
    sfs::create_directories(proj / "assets/gameplay");
    {
        std::ofstream f(proj / "assets/gameplay/door.luau", std::ios::binary);
        f << "local glide = 2\nlocal GLIDE_MAX = 9\nreturn { glide = glide }\n";
    }
    {
        std::ofstream f(proj / "assets/gameplay/lift.luau", std::ios::binary);
        f << "local glide = 4\n";
    }

    h.ed->open_find_in_files("glide");
    CHECK(h.ed->panel_open(editor::Panel::FindInFiles));
    auto& f = h.ed->find_in_files();
    f.include = "*.luau";
    REQUIRE(h.ed->run_find_in_files().ok());
    REQUIRE(f.report);
    CHECK(f.report->matches.size() == 5); // case folded: GLIDE_MAX too (a word the 3d template scripts never use)
    CHECK(f.report->files_matched == 2);
    h.frames(2); // the panel draws its results

    f.match_case = true;
    f.whole_word = true;
    REQUIRE(h.ed->run_find_in_files().ok());
    CHECK(f.report->matches.size() == 4);
    const auto& first = f.report->matches.front();
    CHECK(first.file == "assets/gameplay/door.luau");
    CHECK(first.line == 1);
    CHECK(first.column == 7);

    // Opening a script match lands in the Script Editor at its line.
    REQUIRE(h.ed->studio_script_editor());
    REQUIRE(h.ed->open_find_result(first).ok());
    CHECK(h.ed->script_cursor("gameplay/door.luau").first == 1);

    // A tab with unsaved edits is skipped; the other file is rewritten.
    REQUIRE(h.ed->set_script_text("gameplay/door.luau", "local glide = 3\n").ok());
    f.replacement = "velocity";
    std::vector<std::string> skipped;
    auto r = h.ed->replace_in_project(&skipped);
    REQUIRE(r);
    CHECK(r->replacements == 1);
    REQUIRE(skipped.size() == 1);
    CHECK(skipped.front() == "assets/gameplay/door.luau");
    CHECK(*fs::read_text(proj / "assets/gameplay/lift.luau") == "local velocity = 4\n");

    // Saved, the tab follows the rewritten file.
    REQUIRE(h.ed->revert_script("gameplay/door.luau").ok());
    r = h.ed->replace_in_project(&skipped);
    REQUIRE(r);
    CHECK(r->replacements == 3);
    CHECK(skipped.empty());
    sfs::last_write_time(proj / "assets/gameplay/door.luau", sfs::file_time_type::clock::now() + std::chrono::seconds(2));
    h.ed->poll_script_files();
    CHECK(h.ed->script_text("gameplay/door.luau") == "local velocity = 2\nlocal GLIDE_MAX = 9\nreturn { velocity = velocity }\n");
    CHECK(f.report->matches.empty());

    // An invalid pattern is an error shown in the panel, not a crash.
    f.regex = true;
    f.query = "(";
    CHECK_FALSE(h.ed->run_find_in_files().ok());
    CHECK_FALSE(f.error.empty());
    h.frames(1);

    // The panel searches on a worker thread (ADR-1307): the result arrives on a later frame,
    // a bad pattern still ends as the panel's error, and a cancelled search never lands.
    f.regex = false;
    f.match_case = false;
    f.whole_word = false;
    f.query = "velocity";
    REQUIRE(h.ed->run_find_in_files().ok());
    const std::size_t expect = f.report->matches.size();
    REQUIRE(expect > 0);
    f.report.reset();
    REQUIRE(h.ed->start_find_in_files().ok());
    CHECK(h.ed->find_in_files_running());
    h.frames(1); // the panel draws "Searching..."
    if (h.ed->find_in_files_running()) CHECK(h.ed->wait_for_find_in_files());
    CHECK_FALSE(h.ed->find_in_files_running());
    CHECK_FALSE(h.ed->wait_for_find_in_files());
    REQUIRE(f.report);
    CHECK(f.report->matches.size() == expect);
    CHECK(f.error.empty());
    f.query = "never_in_any_file_xyz";
    REQUIRE(h.ed->start_find_in_files().ok());
    h.ed->cancel_find_in_files();
    CHECK_FALSE(h.ed->find_in_files_running());
    h.frames(2);
    CHECK(f.report->matches.size() == expect); // the cancelled search did not replace the results
    // Cancel interrupts the walk (ADR-1355): with thousands of files the abandoned search ends
    // Cancelled instead of reading on to the end.
    for (int i = 0; i < 3000; ++i) {
        std::ofstream out(proj / "assets" / ("filler_" + std::to_string(i) + ".txt"));
        out << "filler text " << i << "\n";
    }
    REQUIRE(h.ed->start_find_in_files().ok());
    h.ed->cancel_find_in_files();
    CHECK(h.ed->wait_for_abandoned_finds() == 1);
    CHECK(h.ed->wait_for_abandoned_finds() == 0);
    for (int i = 0; i < 3000; ++i) sfs::remove(proj / "assets" / ("filler_" + std::to_string(i) + ".txt"));
    f.regex = true;
    f.query = "(";
    REQUIRE(h.ed->start_find_in_files().ok());
    (void)h.ed->wait_for_find_in_files();
    CHECK_FALSE(f.error.empty());
}

TEST_CASE("studio asset audit: sizes, unused assets and selecting them (ADR-1145)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    const sfs::path proj = h.dir / "Audit";
    REQUIRE(h.ed->create_project(proj, "Audit", "3d").ok());
    h.frames(2);
    CHECK(std::string_view(editor::panel_title(editor::Panel::AssetAudit)) == "Asset Audit");
    h.ed->show_panel(editor::Panel::AssetAudit);
    h.frames(2); // the panel builds the audit when it opens
    REQUIRE(h.ed->asset_audit());
    const auto& a = *h.ed->asset_audit();
    CHECK(a.assets.size() > 0);
    CHECK(a.packed_bytes > 0);
    for (std::size_t i = 1; i < a.assets.size(); ++i) CHECK(a.assets[i - 1].packed_bytes >= a.assets[i].packed_bytes);

    const std::size_t unused = a.unused;
    const std::size_t picked = h.ed->select_unused_assets();
    CHECK(picked == unused);
    if (unused > 0) CHECK(h.ed->selected_assets().size() == unused);
    h.frames(1);

    // Closing the panel drops the audit; it is measured again on the next open.
    h.ed->set_panel_open(editor::Panel::AssetAudit, false);
    h.frames(1);
    CHECK_FALSE(h.ed->asset_audit());
}

TEST_CASE("studio viewport icons: lights and cameras are drawn and clicked as icons (ADR-1146)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Icons", "Icons", "empty").ok());
    h.frames(2);
    scene::Scene& s = h.ed->edit_scene();
    const scene::Entity lamp = h.ed->create_entity(editor::Primitive::PointLight);
    REQUIRE_FALSE(lamp.is_null());
    // Put the lamp between the editor camera and what it looks at: centred and nearest.
    h.ed->camera().target = {0.0f, 0.0f, 0.0f};
    const math::Vec3 eye = h.ed->camera().camera3d().position;
    s.world().get<scene::Transform>(lamp)->position = eye * 0.5f;
    s.update_transforms();
    const math::Vec2 size{640.0f, 360.0f};
    auto icons = h.ed->viewport_icons(size);
    const Uuid lamp_id = s.uuid(lamp);
    auto it = icons.begin();
    while (it != icons.end() && !(it->entity == lamp_id)) ++it;
    REQUIRE(it != icons.end());
    CHECK(it->kind == editor::Editor::ViewportIconKind::Light);
    CHECK(it->pixel.x == doctest::Approx(320.0f).epsilon(0.02));
    CHECK(it->size >= 14.0f);
    CHECK(it->size <= 26.0f);
    for (std::size_t i = 1; i < icons.size(); ++i) CHECK(icons[i - 1].distance >= icons[i].distance);

    // A click on the icon picks the lamp even though it has no mesh.
    CHECK(h.ed->pick(it->pixel, size) == lamp);
    h.ed->select(lamp, false);
    h.frames(2); // drawn, the selected one in the accent colour

    // ADR-1209: a fog volume (no mesh) gets an icon; a cube that is also a trigger does not,
    // since its mesh is already clickable.
    const scene::Entity fog = h.ed->create_entity(editor::Primitive::FogVolume);
    REQUIRE_FALSE(fog.is_null());
    const scene::Entity cube = h.ed->create_entity(editor::Primitive::Cube);
    s.world().add<script::TriggerComponent>(cube);
    s.update_transforms();
    const auto kind_of = [&](scene::Entity e) -> int {
        for (const auto& ic : h.ed->viewport_icons(size))
            if (ic.entity == s.uuid(e)) return static_cast<int>(ic.kind);
        return -1;
    };
    CHECK(kind_of(fog) == static_cast<int>(editor::Editor::ViewportIconKind::FogVolume));
    CHECK(kind_of(cube) == -1);
    s.world().remove<scene::MeshRendererComponent>(cube);
    CHECK(kind_of(cube) == static_cast<int>(editor::Editor::ViewportIconKind::Trigger));
    h.frames(1);

    // Show > Icons off hides them all.
    h.ed->set_show_viewport_icons(false);
    CHECK(h.ed->viewport_icons(size).empty());
    h.ed->set_show_viewport_icons(true);
    CHECK_FALSE(h.ed->viewport_icons(size).empty());
}

TEST_CASE("studio background tasks: running jobs are listed with progress, shown and cancelled (ADR-1147, ADR-1202)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Tasks", "Tasks", "empty").ok());
    auto* q = h.ed->import_queue();
    REQUIRE(q != nullptr);
    CHECK(h.ed->wait_for_imports(std::chrono::minutes(2)));
    using K = editor::Editor::BackgroundTaskKind;
    const auto has = [&](K kind) {
        for (const auto& t : h.ed->background_tasks())
            if (t.kind == kind) return true;
        return false;
    };
    CHECK_FALSE(has(K::Import));
    CHECK_FALSE(h.ed->cancel_background_task(K::Import).ok()); // nothing to cancel
    CHECK(h.ed->cancel_background_task(K::VcsPull).error().code == ErrorCode::Unsupported);
    // The project check can be cancelled; the Problems panel keeps what it had (ADR-1217).
    h.ed->check_project();
    REQUIRE(h.ed->checking_project());
    CHECK(h.ed->cancel_background_task(K::ProjectCheck).ok());
    CHECK_FALSE(h.ed->checking_project());
    CHECK_FALSE(h.ed->cancel_background_task(K::ProjectCheck).ok());
    h.ed->check_project(); // a new check can start while the cancelled one finishes unseen
    h.ed->wait_for_project_check();
    CHECK_FALSE(h.ed->checking_project());
    h.ed->clear_finished_background_tasks();

    const sfs::path tex = h.ed->project()->root() / "assets" / "textures";
    sfs::create_directories(tex);
    auto png = render::encode_png(render::make_checker(64, 4, 0xff3366ccu, 0xff000000u));
    REQUIRE(png.ok());
    REQUIRE(fs::write_atomic(tex / "a.png", *png).ok());
    REQUIRE(fs::write_atomic(tex / "b.png", *png).ok());
    q->set_paused(true);
    REQUIRE(h.ed->reimport_assets().ok());
    const auto tasks = h.ed->background_tasks();
    REQUIRE_FALSE(tasks.empty());
    const auto& imp = tasks.front();
    CHECK(imp.kind == K::Import);
    CHECK(imp.label == "Importing assets");
    CHECK(imp.fraction >= 0.0f);
    CHECK(imp.fraction < 1.0f);
    CHECK(imp.cancellable);
    CHECK(imp.detail.find(" of ") != std::string::npos);
    h.frames(2); // the status bar shows the task button

    h.ed->show_background_task(K::Import);
    CHECK(h.ed->panel_open(editor::Panel::ImportQueue));
    h.ed->clear_finished_background_tasks();
    CHECK(h.ed->cancel_background_task(K::Import).ok());
    CHECK_FALSE(q->progress().busy());
    CHECK_FALSE(has(K::Import));
    // The cancelled import is kept as recently finished, with its last detail (ADR-1202).
    REQUIRE(h.ed->finished_background_tasks().size() == 1);
    CHECK(h.ed->finished_background_tasks().front().kind == K::Import);
    CHECK(h.ed->finished_background_tasks().front().detail.find(" of ") != std::string::npos);
    CHECK(h.ed->finished_background_tasks().front().seconds >= 0.0);
    h.frames(2); // the status bar shows "Done: Importing assets"
    (void)h.ed->background_tasks();
    CHECK(h.ed->finished_background_tasks().size() == 1); // noted once, not every frame
    h.ed->clear_finished_background_tasks();
    CHECK(h.ed->finished_background_tasks().empty());
    q->set_paused(false);
    for (int k = 0; k < static_cast<int>(K::Count); ++k)
        CHECK(std::string(editor::Editor::background_task_name(static_cast<K>(k))).size() > 3);
}

TEST_CASE("studio notification history: messages are kept with their time and unread counts (ADR-1148, ADR-1199)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Notes", "Notes", "empty").ok());
    h.ed->clear_notifications();
    CHECK(h.ed->notifications().empty());
    CHECK(h.ed->unread_notifications() == 0);
    const auto before = std::chrono::system_clock::now();
    h.ed->notify("Saved scene");
    h.ed->notify("Export failed: disk full", true);
    h.ed->notify(std::string(300, 'x') + "\nsecond line");
    REQUIRE(h.ed->notifications().size() == 3);
    CHECK(h.ed->notifications()[0].text == "Saved scene");
    CHECK_FALSE(h.ed->notifications()[0].error);
    CHECK(h.ed->notifications()[1].error);
    CHECK(h.ed->notifications()[1].at >= before);
    CHECK(h.ed->unread_notifications() == 3);
    CHECK(h.ed->unread_notification_errors() == 1);
    h.frames(2); // the status bar draws the latest one (long and multi-line) and the unread count
    h.ed->mark_notifications_read();
    CHECK(h.ed->unread_notifications() == 0);
    CHECK(h.ed->unread_notification_errors() == 0);
    CHECK(h.ed->notifications().size() == 3);
    for (int i = 0; i < 250; ++i) h.ed->notify(std::format("message {}", i));
    CHECK(h.ed->notifications().size() == 200); // oldest dropped
    CHECK(h.ed->notifications().back().text == "message 249");
    // Repeats of the latest message are grouped into one row (ADR-1199); a different message,
    // or the same text with another severity, starts a new row.
    h.ed->clear_notifications();
    for (int i = 0; i < 5; ++i) h.ed->notify("Shader compile failed", true);
    REQUIRE(h.ed->notifications().size() == 1);
    CHECK(h.ed->notifications().back().count == 5);
    CHECK(h.ed->unread_notifications() == 5);
    CHECK(h.ed->unread_notification_errors() == 5);
    h.ed->notify("Shader compile failed");
    h.ed->notify("Saved scene");
    // ADR-1446: a repeat of an earlier row groups into it too, and the row moves to the end.
    h.ed->notify("Shader compile failed", true);
    REQUIRE(h.ed->notifications().size() == 3);
    CHECK(h.ed->notifications().back().count == 6);
    CHECK(h.ed->notifications().back().error);
    CHECK(h.ed->notifications().back().first_at <= h.ed->notifications().back().at);
    CHECK(h.ed->notifications()[0].text == "Shader compile failed");
    CHECK_FALSE(h.ed->notifications()[0].error); // the info message keeps its own row
    CHECK(h.ed->notifications()[1].text == "Saved scene");
    h.ed->clear_notifications();
    for (int i = 0; i < 3; ++i) {
        h.ed->notify("A");
        h.ed->notify("B");
    }
    REQUIRE(h.ed->notifications().size() == 2); // A, B, A, B, A, B keeps two rows
    CHECK(h.ed->notifications()[0].text == "A");
    CHECK(h.ed->notifications()[0].count == 3);
    CHECK(h.ed->notifications()[1].text == "B");
    CHECK(h.ed->notifications()[1].count == 3);
    CHECK(h.ed->unread_notifications() == 6);
    h.frames(1); // the grouped row and the status bar's repeat count draw
    h.ed->clear_notifications();
    CHECK(h.ed->notifications().empty());
    h.frames(1);

    // ADR-1212: a notification can carry one button; it runs from the history and status bar.
    int runs = 0;
    h.ed->notify("Exported the game", "Show in Folder", [&runs] { ++runs; });
    REQUIRE(h.ed->notifications().back().actions.size() == 1);
    CHECK(h.ed->notifications().back().actions[0].label == "Show in Folder");
    CHECK(h.ed->run_notification_action(0));
    CHECK(runs == 1);
    h.ed->notify("plain message");
    CHECK_FALSE(h.ed->run_notification_action(0));
    CHECK(h.ed->run_notification_action(1)); // the earlier one still has its button
    CHECK(runs == 2);
    CHECK_FALSE(h.ed->run_notification_action(10000));
    // ADR-1446: several buttons, run by index; empty ones are dropped and at most three are kept.
    int opened = 0, shown = 0;
    h.ed->notify("Built the player", {{"Open", [&opened] { ++opened; }}, {"", [] {}}, {"Show in Folder", [&shown] { ++shown; }},
                                      {"Copy Path", [] {}}, {"Fourth", [] {}}});
    const auto& acts = h.ed->notifications().back().actions;
    REQUIRE(acts.size() == 3);
    CHECK(acts[0].label == "Open");
    CHECK(acts[1].label == "Show in Folder");
    CHECK(acts[2].label == "Copy Path");
    CHECK(h.ed->run_notification_action(0, 1));
    CHECK(shown == 1);
    CHECK(h.ed->run_notification_action(0, 0));
    CHECK(opened == 1);
    CHECK_FALSE(h.ed->run_notification_action(0, 3));
    // A plain repeat keeps the buttons; a repeat with buttons replaces them.
    h.ed->notify("Built the player");
    CHECK(h.ed->notifications().back().actions.size() == 3);
    h.ed->notify("Built the player", "Run", [] {});
    REQUIRE(h.ed->notifications().back().actions.size() == 1);
    CHECK(h.ed->notifications().back().actions[0].label == "Run");
    h.frames(1);
}

TEST_CASE("studio script navigation: go to definition, references and rename (ADR-1149)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Nav", "Nav", "empty").ok());
    const sfs::path proj = h.ed->project()->root();
    sfs::create_directories(proj / "assets/scripts/lib");
    REQUIRE(fs::write_text_atomic(proj / "assets/scripts/lib/util.luau", "local M = {}\nfunction M.clamp_speed(v)\n    return v\nend\nreturn M\n").ok());
    REQUIRE(fs::write_text_atomic(proj / "assets/scripts/enemy.luau", "local Enemy = {}\n\nfunction Enemy:chase(target)\n    return target\nend\n\nreturn Enemy\n").ok());
    const std::string mover = "local util = require(\"./lib/util\")\n"
                              "local speed = 2\n"
                              "local function step(dt)\n"
                              "    return util.clamp_speed(dt * speed)\n"
                              "end\n"
                              "function update(self, dt)\n"
                              "    self.enemy:chase(step(dt))\n"
                              "end\n";
    REQUIRE(fs::write_text_atomic(proj / "assets/scripts/mover.luau", mover).ok());
    REQUIRE(h.ed->edit_in_studio("scripts/mover.luau").ok());
    h.frames(1);

    // A local in the same script: the caret moves to its declaration.
    auto def = h.ed->go_to_definition("scripts/mover.luau", 4, 34);
    REQUIRE(def.ok());
    CHECK(*def == "scripts/mover.luau");
    h.frames(1);
    CHECK(h.ed->script_cursor("scripts/mover.luau") == std::pair(2, 7));

    // A member another script defines opens that script at the function.
    auto other = h.ed->go_to_definition("scripts/mover.luau", 7, 17);
    REQUIRE(other.ok());
    CHECK(*other == "scripts/enemy.luau");
    h.frames(1);
    CHECK(h.ed->script_cursor("scripts/enemy.luau").first == 3);

    // require("./lib/util") opens the module.
    auto mod = h.ed->go_to_definition("scripts/mover.luau", 1, 26);
    REQUIRE(mod.ok());
    CHECK(*mod == "scripts/lib/util.luau");
    CHECK_FALSE(h.ed->go_to_definition("scripts/mover.luau", 4, 5).ok()); // the `return` keyword

    // References and rename.
    auto refs = h.ed->script_symbol_at("scripts/mover.luau", 2, 8);
    REQUIRE(refs.ok());
    CHECK(refs->references.size() == 2);
    auto n = h.ed->rename_script_symbol("scripts/mover.luau", 2, 8, "top_speed");
    REQUIRE(n.ok());
    CHECK(*n == 2);
    CHECK(h.ed->script_text("scripts/mover.luau").find("dt * top_speed") != std::string::npos);
    CHECK(h.ed->script_modified("scripts/mover.luau"));
    CHECK_FALSE(h.ed->rename_script_symbol("scripts/mover.luau", 7, 17, "follow").ok()); // a member
    CHECK_FALSE(h.ed->rename_script_symbol("scripts/mover.luau", 2, 8, "local").ok());   // a keyword
    h.frames(2);
}

TEST_CASE("studio script hover documentation and signature help (ADR-1150)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Docs", "Docs", "empty").ok());
    const sfs::path proj = h.ed->project()->root();
    sfs::create_directories(proj / "assets/scripts");
    const std::string src = "local M = {}\n"
                            "function M:update(dt)\n"
                            "    local p = scene.find(\"Player\")\n"
                            "    self.entity:set(\"Light\", {intensity = 2}, \n"
                            "end\n"
                            "return M\n";
    REQUIRE(fs::write_text_atomic(proj / "assets/scripts/docs.luau", src).ok());
    REQUIRE(h.ed->edit_in_studio("scripts/docs.luau").ok());
    h.frames(1);

    const script::ApiDoc* d = h.ed->script_doc_at("scripts/docs.luau", 3, 22);
    REQUIRE(d != nullptr);
    CHECK(d->symbol == "scene.find");
    const script::ApiDoc* cb = h.ed->script_doc_at("scripts/docs.luau", 2, 13);
    REQUIRE(cb != nullptr);
    CHECK(cb->symbol == "M:update");
    CHECK(h.ed->script_doc_at("scripts/docs.luau", 1, 3) == nullptr); // `local`
    CHECK(h.ed->script_doc_at("missing.luau", 1, 1) == nullptr);

    // Inside the table argument of entity:set: the second parameter.
    REQUIRE(h.ed->set_script_cursor("scripts/docs.luau", 4, 31).ok());
    h.frames(1);
    script::SignatureHelp s = h.ed->script_signature_help("scripts/docs.luau");
    REQUIRE(s.doc != nullptr);
    CHECK(s.doc->symbol == "entity:set");
    CHECK(s.argument == 1);
    CHECK(s.parameter == "fields");
    REQUIRE(h.ed->set_script_cursor("scripts/docs.luau", 5, 1).ok());
    h.frames(1);
    CHECK(h.ed->script_signature_help("scripts/docs.luau").doc == nullptr);
    h.frames(2);
}

TEST_CASE("studio reference viewer: graph of users and dependencies (ADR-1152)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Ref View", "Ref View", "3d").ok());
    const sfs::path root = h.ed->project()->root();
    sfs::create_directories(root / "assets" / "scripts");
    std::ofstream(root / "assets" / "scripts" / "spin.luau") << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    const auto e = h.ed->create_entity(editor::Primitive::Empty);
    auto& w = h.ed->active_scene().world();
    w.add<script::ScriptComponent>(e);
    w.get<script::ScriptComponent>(e)->script = "scripts/spin.luau";
    REQUIRE(h.ed->save_scene().ok());

    CHECK(std::string_view(editor::panel_title(editor::Panel::ReferenceViewer)) == "Reference Viewer");
    CHECK_FALSE(h.ed->open_reference_viewer("").ok());
    REQUIRE(h.ed->open_reference_viewer("assets/scripts/spin.luau").ok());
    REQUIRE(h.ed->reference_viewer_graph());
    const auto& g = *h.ed->reference_viewer_graph();
    REQUIRE_FALSE(g.nodes.empty());
    CHECK(g.nodes[0].file == "assets/scripts/spin.luau");
    CHECK(g.find(h.ed->scene_path()) != std::string::npos);
    CHECK(g.min_depth() < 0);
    h.frames(2);

    // No user steps: only the script and what it uses remain.
    h.ed->set_reference_viewer_depths(0, 2);
    REQUIRE(h.ed->reference_viewer_graph());
    CHECK(h.ed->reference_viewer_graph()->find(h.ed->scene_path()) == std::string::npos);
    h.ed->refresh_reference_viewer();
    h.frames(1);
    h.ed->set_panel_open(editor::Panel::ReferenceViewer, false);
    h.frames(1);
}

TEST_CASE("studio data table editor: ranges copy, paste, fill and clear like a spreadsheet (ADR-1219)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Ranges", "Ranges", "3d").ok());
    h.frames(1);
    REQUIRE(h.ed->create_data_table("data/fruit"));
    using R = editor::Editor::DataRange;
    const auto cell = [&](std::size_t r, std::size_t c) { return h.ed->data_table()->rows[r].cells[c]; };
    h.frames(2);

    // Tab-separated text with spreadsheet quoting; rows past the end are added.
    const std::string text = "a\tApple\t2\nb\t\"Big \"\"B\"\"\"\tx\n";
    const auto wrote = h.ed->paste_data_table(R{0, 0, 0, 0}, text);
    REQUIRE(wrote);
    CHECK(*wrote == R{0, 0, 1, 2});
    REQUIRE(h.ed->data_table()->rows.size() == 2);
    CHECK(cell(0, 0) == "a");
    CHECK(cell(1, 1) == "Big \"B\"");
    CHECK(cell(1, 2) == "x"); // kept and shown red, like a typed cell
    CHECK(h.ed->data_table()->row("b") == 1);
    REQUIRE(h.ed->undo_data_table()); // one undo step
    CHECK(h.ed->data_table()->rows.size() == 1);
    CHECK(cell(0, 0) == "first");
    REQUIRE(h.ed->redo_data_table());
    CHECK(h.ed->copy_data_table_range(R{0, 0, 1, 2}) == text);

    // Too wide for the columns to the right is refused; one cell fills a range.
    CHECK_FALSE(h.ed->paste_data_table(R{0, 2, 0, 2}, "1\t2").ok());
    const auto filled = h.ed->paste_data_table(R{0, 2, 1, 2}, "7");
    REQUIRE(filled);
    CHECK(*filled == R{0, 2, 1, 2});
    CHECK(cell(0, 2) == "7");
    CHECK(cell(1, 2) == "7");
    CHECK_FALSE(h.ed->paste_data_table(R{0, 0, 0, 0}, "").ok());

    // Ranges are ordered and clamped; with a filter they cover only matching rows.
    h.ed->set_data_table_range(R{9, 2, 0, 0});
    REQUIRE(h.ed->data_table_range());
    CHECK(*h.ed->data_table_range() == R{0, 0, 1, 2});
    h.frames(2); // drawn highlighted
    h.ed->set_data_table_filter("apple");
    CHECK(h.ed->copy_data_table_range(R{0, 0, 1, 2}) == "a\tApple\t7\n");
    REQUIRE(h.ed->clear_data_table_range(R{0, 1, 1, 2}).ok());
    CHECK(cell(0, 1).empty());
    CHECK(cell(1, 1) == "Big \"B\""); // hidden by the filter, left alone
    h.ed->set_data_table_filter("");
    CHECK_FALSE(h.ed->clear_data_table_range(R{0, 0, 1, 0}).ok()); // keys are kept
    CHECK(cell(0, 0) == "a");
    h.ed->set_data_table_range(std::nullopt);
    CHECK_FALSE(h.ed->data_table_range());
    h.frames(2);
}

TEST_CASE("studio data table editor: edit, validate, undo and save (ADR-1154)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Tables", "Tables", "3d").ok());
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::DataTableEditor)) == "Data Table Editor");
    const auto id = h.ed->create_data_table("data/items");
    REQUIRE(id);
    CHECK(h.ed->data_table_path() == "data/items.vtable");
    REQUIRE(h.ed->data_table());
    CHECK(h.ed->data_table()->columns.size() == 3);
    h.frames(2);

    REQUIRE(h.ed->add_data_table_column("damage", gameplay::DataType::Int).ok());
    CHECK_FALSE(h.ed->add_data_table_column("damage", gameplay::DataType::Int).ok());
    CHECK_FALSE(h.ed->add_data_table_column("2x", gameplay::DataType::Int).ok());
    const std::size_t row = h.ed->add_data_table_row();
    CHECK(row == 1);
    REQUIRE(h.ed->set_data_table_cell(row, 0, "sword").ok());
    CHECK_FALSE(h.ed->set_data_table_cell(row, 3, "lots").ok()); // kept, shown red
    CHECK(h.ed->data_table_dirty());
    CHECK_FALSE(h.ed->save_data_table().ok());                  // refused while invalid
    REQUIRE(h.ed->set_data_table_cell(row, 3, "12").ok());
    h.frames(2);

    CHECK(h.ed->undo_data_table());
    CHECK(h.ed->data_table()->rows[row].cells[3] == "lots");
    CHECK(h.ed->redo_data_table());
    CHECK(h.ed->data_table()->rows[row].cells[3] == "12");
    REQUIRE(h.ed->sort_data_table(0).ok());
    CHECK(h.ed->data_table()->rows[0].key() == "first");
    REQUIRE(h.ed->move_data_table_row(1, -1).ok());
    CHECK(h.ed->data_table()->rows[0].key() == "sword");
    REQUIRE(h.ed->duplicate_data_table_row(0).ok());
    CHECK(h.ed->data_table()->rows[1].key() == "sword_2");
    REQUIRE(h.ed->remove_data_table_row(1).ok());
    CHECK_FALSE(h.ed->remove_data_table_column(0).ok());
    CHECK_FALSE(h.ed->set_data_table_column(0, "id", gameplay::DataType::Int).ok());
    REQUIRE(h.ed->set_data_table_column(2, "weight", gameplay::DataType::Number).ok());

    REQUIRE(h.ed->save_data_table().ok());
    CHECK_FALSE(h.ed->data_table_dirty());
    auto text = fs::read_text(h.ed->project()->root() / "assets" / "data" / "items.vtable");
    REQUIRE(text);
    auto back = gameplay::parse_data_table(*text);
    REQUIRE(back);
    CHECK(*back == *h.ed->data_table());
    CHECK(back->find("sword")->cells[3] == "12");
    CHECK(back->columns[2].name == "weight");

    // Another table cannot open over unsaved edits; a broken file opens with its error shown.
    REQUIRE(h.ed->set_data_table_cell(0, 1, "Sword").ok());
    REQUIRE(fs::write_text_atomic(h.ed->project()->root() / "assets" / "data" / "bad.vtable", "id,n:int\na,x\n").ok());
    REQUIRE(h.ed->reimport_assets().ok());
    CHECK_FALSE(h.ed->open_data_table("data/bad.vtable").ok());
    CHECK(h.ed->data_table_path() == "data/items.vtable");
    h.ed->revert_data_table();
    CHECK(h.ed->open_data_table("data/bad.vtable").error().message.find("bad.vtable:2") != std::string::npos);
    CHECK_FALSE(h.ed->data_table());
    h.frames(2);
    h.ed->set_panel_open(editor::Panel::DataTableEditor, false);
    h.frames(1);
}

TEST_CASE("studio curve editor: keys, channels, presets, undo and save (ADR-1159)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "Curves", "Curves", "3d").ok());
    h.frames(1);
    CHECK(std::string_view(editor::panel_title(editor::Panel::CurveEditor)) == "Curve Editor");
    const auto id = h.ed->create_curve("curves/falloff");
    REQUIRE(id);
    CHECK(h.ed->curve_path() == "curves/falloff.vcurve");
    REQUIRE(h.ed->curve());
    REQUIRE(h.ed->curve()->channels.size() == 1);
    CHECK(h.ed->curve()->channels[0].keys.size() == 2);
    h.frames(2);

    // A key added without a value lies on the curve.
    const float before = h.ed->curve()->evaluate(0.25f);
    const auto k = h.ed->curve_add_key(0, 0.25f);
    REQUIRE(k);
    CHECK(*k == 1);
    CHECK(h.ed->curve()->channels[0].keys[1].value == doctest::Approx(before));
    CHECK(h.ed->curve_dirty());
    gameplay::CurveKey moved = h.ed->curve()->channels[0].keys[1];
    moved.time = 2;
    moved.value = 5;
    moved.interp = gameplay::CurveInterp::Linear;
    const auto at = h.ed->curve_set_key(0, 1, moved);
    REQUIRE(at);
    CHECK(*at == 2); // re-sorted after the key at t = 1
    moved.time = 1;
    CHECK_FALSE(h.ed->curve_set_key(0, 2, moved).ok()); // lands on another key
    gameplay::CurveKey heavy = h.ed->curve()->channels[0].keys[2];
    heavy.out_weight = 0; // ADR-1373: handle weights are above 0 and at most 1
    CHECK_FALSE(h.ed->curve_set_key(0, 2, heavy).ok());
    heavy.out_weight = 0.8f;
    REQUIRE(h.ed->curve_set_key(0, 2, heavy).ok());
    CHECK(h.ed->curve()->channels[0].keys[2].out_weight == doctest::Approx(0.8f));
    REQUIRE(h.ed->curve_set_wrap(0, gameplay::CurveWrap::Clamp, gameplay::CurveWrap::Loop).ok());
    h.frames(2);

    CHECK(h.ed->undo_curve());
    CHECK(h.ed->curve()->channels[0].post == gameplay::CurveWrap::Clamp);
    CHECK(h.ed->redo_curve());
    CHECK(h.ed->curve()->channels[0].post == gameplay::CurveWrap::Loop);

    // Channels.
    CHECK_FALSE(h.ed->curve_add_channel("2x").ok());
    CHECK_FALSE(h.ed->curve_add_channel("value").ok());
    const auto g = h.ed->curve_add_channel("glow");
    REQUIRE(g);
    CHECK(*g == 1);
    CHECK(h.ed->curve_active_channel() == 1);
    CHECK(h.ed->curve()->channels[1].keys == h.ed->curve()->channels[0].keys);
    REQUIRE(h.ed->curve_apply_preset(1, editor::Editor::CurvePreset::EaseIn).ok());
    CHECK(h.ed->curve()->channels[1].evaluate(0.5f) == doctest::Approx(0.25f)); // s^2
    REQUIRE(h.ed->curve_apply_preset(1, editor::Editor::CurvePreset::Bell).ok());
    CHECK(h.ed->curve()->channels[1].evaluate(1.0f) == doctest::Approx(0.0f));
    REQUIRE(h.ed->curve_rename_channel(1, "pulse").ok());
    CHECK_FALSE(h.ed->curve_rename_channel(1, "value").ok());
    REQUIRE(h.ed->curve_remove_key(1, 1).ok());
    h.frames(2);

    REQUIRE(h.ed->save_curve().ok());
    CHECK_FALSE(h.ed->curve_dirty());
    auto text = fs::read_text(h.ed->project()->root() / "assets" / "curves" / "falloff.vcurve");
    REQUIRE(text);
    auto back = gameplay::parse_curve(*text);
    REQUIRE(back);
    CHECK(*back == *h.ed->curve());
    CHECK(back->channel("pulse") == 1);
    REQUIRE(h.ed->curve_remove_channel(1).ok());
    CHECK_FALSE(h.ed->curve_remove_channel(0).ok()); // the last channel stays

    // Another curve cannot open over unsaved edits; a broken file opens with its error shown.
    REQUIRE(fs::write_text_atomic(h.ed->project()->root() / "assets" / "curves" / "bad.vcurve", "{\"channels\": []}\n").ok());
    REQUIRE(h.ed->reimport_assets().ok());
    CHECK_FALSE(h.ed->open_curve("curves/bad.vcurve").ok());
    CHECK(h.ed->curve_path() == "curves/falloff.vcurve");
    h.ed->revert_curve();
    CHECK(h.ed->curve()->channels.size() == 2);
    CHECK(h.ed->open_curve("curves/bad.vcurve").error().message.find("at least one channel") != std::string::npos);
    CHECK_FALSE(h.ed->curve());
    h.frames(2);
    h.ed->set_panel_open(editor::Panel::CurveEditor, false);
    h.frames(1);
}

TEST_CASE("studio curve editor: several keys are selected, moved, deleted and pasted together (ADR-1218)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "MultiKey", "MultiKey", "3d").ok());
    h.frames(1);
    REQUIRE(h.ed->create_curve("curves/wave"));
    for (float t : {0.25f, 0.5f, 0.75f}) REQUIRE(h.ed->curve_add_key(0, t, t * 2));
    const auto keys = [&] { return h.ed->curve()->channels[0].keys; };
    REQUIRE(keys().size() == 5);
    h.frames(2);

    // Selection is sorted, de-duplicated and keeps the primary key in it.
    h.ed->curve_select_keys({3, 1, 3, 2, 99});
    CHECK(h.ed->curve_selected_keys() == std::vector<std::size_t>{1, 2, 3});
    h.frames(1); // the panel keeps a valid selection as it is
    CHECK(h.ed->curve_selected_keys() == std::vector<std::size_t>{1, 2, 3});

    // A group move is one undo step and cannot pass an unselected key.
    CHECK_FALSE(h.ed->curve_move_keys(0, {1, 2}, 0.5f, 0).ok()); // key 2 would pass key 3
    CHECK_FALSE(h.ed->curve_move_keys(0, {1}, -0.3f, 0).ok());   // key 1 would pass key 0
    REQUIRE(h.ed->curve_move_keys(0, {1, 2, 3}, 0.1f, 1.0f).ok());
    CHECK(keys()[1].time == doctest::Approx(0.35f));
    CHECK(keys()[3].time == doctest::Approx(0.85f));
    CHECK(keys()[2].value == doctest::Approx(2.0f));
    CHECK(keys()[0].time == doctest::Approx(0.0f));
    REQUIRE(h.ed->undo_curve());
    CHECK(keys()[1].time == doctest::Approx(0.25f));
    CHECK(keys()[3].value == doctest::Approx(1.5f));
    REQUIRE(h.ed->redo_curve());

    // Copy keeps times relative to the first key; paste replaces keys at the same times.
    h.ed->curve_select_keys({1, 2});
    CHECK(h.ed->curve_copy_keys() == 2);
    const auto pasted = h.ed->curve_paste_keys(0, 0.0f);
    REQUIRE(pasted);
    CHECK(*pasted == std::vector<std::size_t>{0, 1}); // the key at t = 0 was replaced
    CHECK(keys().size() == 6);
    CHECK(keys()[0].value == doctest::Approx(1.5f));
    CHECK(keys()[1].time == doctest::Approx(0.25f));
    CHECK(h.ed->curve_selected_keys() == *pasted);
    REQUIRE(h.ed->undo_curve());
    CHECK(keys().size() == 5);
    REQUIRE(h.ed->redo_curve());

    // The system clipboard carries keys between Studio windows (ADR-1222); other text there
    // leaves the keys copied here.
    const std::string two = ImGui::GetClipboardText();
    CHECK(two.find("gamut_curve_keys") != std::string::npos);
    h.ed->curve_select_keys({5});
    REQUIRE(h.ed->curve_copy_keys() == 1);
    ImGui::SetClipboardText(two.c_str()); // "from another window"
    auto from_other = h.ed->curve_paste_keys(0, 3.0f);
    REQUIRE(from_other);
    CHECK(from_other->size() == 2);
    CHECK(keys().back().time == doctest::Approx(3.25f));
    REQUIRE(h.ed->undo_curve());
    ImGui::SetClipboardText("hello");
    from_other = h.ed->curve_paste_keys(0, 3.0f);
    REQUIRE(from_other);
    CHECK(from_other->size() == 2); // the two keys taken from the clipboard above are kept
    REQUIRE(h.ed->undo_curve());
    CHECK(keys().size() == 6);

    // Deleting the selection is one undo step.
    REQUIRE(h.ed->curve_remove_keys(0, {0, 1, 2}).ok());
    CHECK(keys().size() == 3);
    CHECK(h.ed->curve_selected_keys().empty());
    CHECK_FALSE(h.ed->curve_remove_keys(0, {7}).ok());
    REQUIRE(h.ed->undo_curve());
    CHECK(keys().size() == 6);

    // A bad channel is refused, and snap is a plain toggle.
    CHECK_FALSE(h.ed->curve_paste_keys(5, 0.0f).ok());
    CHECK_FALSE(h.ed->curve_snap());
    h.ed->set_curve_snap(true);
    CHECK(h.ed->curve_snap());
    h.frames(2);

    // Snap steps of your own (ADR-1308); nonsense falls back to the grid.
    CHECK(h.ed->curve_snap_step() == std::pair{0.0f, 0.0f});
    h.ed->set_curve_snap_step(0.125f, 0.5f);
    CHECK(h.ed->curve_snap_step() == std::pair{0.125f, 0.5f});
    h.frames(1); // the step fields draw
    h.ed->set_curve_snap_step(-1.0f, std::numeric_limits<float>::infinity());
    CHECK(h.ed->curve_snap_step() == std::pair{0.0f, 0.0f});

    // Modes for several keys at once, one undo step each.
    REQUIRE(keys().size() == 6);
    REQUIRE(h.ed->curve_set_keys_interp(0, {1, 2, 3}, gameplay::CurveInterp::Constant).ok());
    for (std::size_t i : {1, 2, 3}) CHECK(keys()[i].interp == gameplay::CurveInterp::Constant);
    CHECK(keys()[0].interp != gameplay::CurveInterp::Constant);
    REQUIRE(h.ed->undo_curve());
    CHECK(keys()[2].interp != gameplay::CurveInterp::Constant);
    REQUIRE(h.ed->curve_set_keys_tangent(0, {1, 2}, gameplay::CurveTangent::Broken).ok());
    CHECK(keys()[1].tangent == gameplay::CurveTangent::Broken);
    CHECK(keys()[2].tangent == gameplay::CurveTangent::Broken);
    CHECK(std::isfinite(keys()[1].in_slope));
    CHECK_FALSE(h.ed->curve_set_keys_tangent(0, {}, gameplay::CurveTangent::Flat).ok());
    CHECK_FALSE(h.ed->curve_set_keys_interp(9, {0}, gameplay::CurveInterp::Linear).ok());
    // Slopes for several keys at once (ADR-1450): one undo step, Broken unless a User key keeps
    // equal sides, and the unchanged side keeps each key's own slope.
    {
        const float keep2 = keys()[2].out_slope;
        REQUIRE(h.ed->curve_set_keys_slopes(0, {1, 2}, 0.75f, std::nullopt).ok());
        CHECK(keys()[1].in_slope == 0.75f);
        CHECK(keys()[2].in_slope == 0.75f);
        CHECK(keys()[2].out_slope == keep2);
        CHECK(keys()[1].tangent == gameplay::CurveTangent::Broken);
        REQUIRE(h.ed->undo_curve());
        CHECK(keys()[1].in_slope != 0.75f);
        REQUIRE(h.ed->curve_set_keys_tangent(0, {1, 2, 3}, gameplay::CurveTangent::User).ok());
        REQUIRE(h.ed->curve_set_keys_slopes(0, {1, 2, 3}, -2.0f, -2.0f).ok());
        for (std::size_t i : {1, 2, 3}) {
            CHECK(keys()[i].tangent == gameplay::CurveTangent::User);
            CHECK(keys()[i].in_slope == -2.0f);
            CHECK(keys()[i].out_slope == -2.0f);
        }
        // An Auto key given one side becomes Broken with its other side kept as it was drawn.
        REQUIRE(h.ed->curve_set_keys_tangent(0, {4}, gameplay::CurveTangent::Flat).ok());
        REQUIRE(h.ed->curve_set_keys_slopes(0, {3, 4}, std::nullopt, 1.0f).ok());
        CHECK(keys()[3].tangent == gameplay::CurveTangent::Broken);
        CHECK(keys()[3].in_slope == -2.0f);
        CHECK(keys()[4].tangent == gameplay::CurveTangent::Broken);
        CHECK(keys()[4].in_slope == 0.0f);
        CHECK(keys()[4].out_slope == 1.0f);
        // Merged edits (a field drag) are one undo step together.
        const float before = keys()[1].out_slope;
        REQUIRE(h.ed->curve_set_keys_slopes(0, {1, 2}, std::nullopt, 3.0f, true).ok());
        REQUIRE(h.ed->curve_set_keys_slopes(0, {1, 2}, std::nullopt, 4.0f, true).ok());
        CHECK(keys()[1].out_slope == 4.0f);
        REQUIRE(h.ed->undo_curve());
        CHECK(keys()[1].out_slope == before);
        CHECK_FALSE(h.ed->curve_set_keys_slopes(0, {1}, std::numeric_limits<float>::quiet_NaN(), std::nullopt).ok());
        CHECK_FALSE(h.ed->curve_set_keys_slopes(0, {}, 1.0f, std::nullopt).ok());
        CHECK_FALSE(h.ed->curve_set_keys_slopes(9, {0}, 1.0f, std::nullopt).ok());
        // The key bar draws the shared fields for a mixed and an all-User selection.
        h.ed->curve_select_keys({1, 2, 3});
        h.frames(1);
        REQUIRE(h.ed->curve_set_keys_tangent(0, {1, 2, 3}, gameplay::CurveTangent::User).ok());
        h.frames(1);
        h.ed->curve_select_keys({});
    }
    // Easing segments (ADR-1391) are set like the others; values past the last mode are refused.
    REQUIRE(h.ed->curve_set_keys_interp(0, {1, 2}, gameplay::CurveInterp::EaseOutBounce).ok());
    CHECK(keys()[1].interp == gameplay::CurveInterp::EaseOutBounce);
    CHECK(keys()[2].interp == gameplay::CurveInterp::EaseOutBounce);
    CHECK_FALSE(h.ed->curve_set_keys_interp(0, {1}, static_cast<gameplay::CurveInterp>(gameplay::kCurveInterpCount)).ok());
    REQUIRE(h.ed->undo_curve());
    CHECK(keys()[1].interp != gameplay::CurveInterp::EaseOutBounce);
    // CSS steps() and cubic-bezier() segments (ADR-1417): set like the others, and a key that uses
    // one draws its parameter fields (Steps and Jump; the four Bezier numbers and Preset).
    for (const auto mode : {gameplay::CurveInterp::Steps, gameplay::CurveInterp::CubicBezier}) {
        REQUIRE(h.ed->curve_set_keys_interp(0, {1}, mode).ok());
        CHECK(keys()[1].interp == mode);
        h.ed->curve_select_keys({1});
        h.frames(2);
        CHECK(keys()[1].steps == 1u); // the defaults: one jump-end step, CSS ease
        CHECK(keys()[1].bezier == gameplay::kCurveDefaultBezier);
        REQUIRE(h.ed->undo_curve());
        CHECK(keys()[1].interp != mode);
    }
    // CSS linear() points and springs (ADR-1440): set like the others and draw their fields; a
    // pasted CSS linear() argument list becomes the key's points as one undo step.
    for (const auto mode : {gameplay::CurveInterp::Points, gameplay::CurveInterp::Spring}) {
        REQUIRE(h.ed->curve_set_keys_interp(0, {1}, mode).ok());
        h.ed->curve_select_keys({1});
        h.frames(2);
        CHECK(keys()[1].points.size() == 2); // linear(0, 1)
        CHECK(keys()[1].spring == gameplay::kCurveDefaultSpring);
        REQUIRE(h.ed->undo_curve());
        CHECK(keys()[1].interp != mode);
    }
    REQUIRE(h.ed->curve_set_key_css_linear(0, 1, "linear(0, 0.25 75%, 1)").ok());
    CHECK(keys()[1].interp == gameplay::CurveInterp::Points);
    CHECK(keys()[1].points == std::vector<gameplay::CurvePoint>{{0, 0}, {0.75f, 0.25f}, {1, 1}});
    h.ed->curve_select_keys({1});
    h.frames(2);
    CHECK_FALSE(h.ed->curve_set_key_css_linear(0, 1, "0, banana").ok());
    CHECK_FALSE(h.ed->curve_set_key_css_linear(0, 99, "0, 1").ok());
    CHECK(keys()[1].points.size() == 3);
    REQUIRE(h.ed->undo_curve());
    CHECK(keys()[1].interp != gameplay::CurveInterp::Points);
    h.ed->curve_select_keys({1, 2, 3});
    h.frames(2); // the several-key fields draw
    CHECK(h.ed->curve_selected_keys() == std::vector<std::size_t>{1, 2, 3});
}

TEST_CASE("studio code font: JetBrains Mono installs and is monospace (ADR-1160)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    ImFont* mono = nullptr;
    ImFont* body = nullptr;
    for (ImFont* f : ImGui::GetIO().Fonts->Fonts) {
        if (std::string_view(f->GetDebugName()) == "JetBrains Mono") mono = f;
        if (std::string_view(f->GetDebugName()) == "Inter Medium") body = f;
    }
    REQUIRE(mono);
    REQUIRE(body);
    CHECK(ImGui::GetIO().FontDefault == body); // the body font stays the default
    // Every glyph the Script Editor draws advances by the same width, which TextEditor relies on.
    const float size = 15.0f;
    const float w_i = mono->CalcTextSizeA(size, FLT_MAX, 0.0f, "iiiiiiii").x;
    const float w_m = mono->CalcTextSizeA(size, FLT_MAX, 0.0f, "MMMMMMMM").x;
    const float w_c = mono->CalcTextSizeA(size, FLT_MAX, 0.0f, "\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96\xd0\x96").x; // Cyrillic Zhe
    CHECK(w_i == doctest::Approx(w_m).epsilon(0.001));
    CHECK(w_c == doctest::Approx(w_m).epsilon(0.001));
    CHECK(body->CalcTextSizeA(size, FLT_MAX, 0.0f, "iiiiiiii").x < body->CalcTextSizeA(size, FLT_MAX, 0.0f, "MMMMMMMM").x);
    // Studio draws code with it: open a script and run frames with the Script Editor and Console open.
    REQUIRE(h.ed->create_project(h.dir / "Mono", "Mono", "3d").ok());
    h.frames(1);
    REQUIRE(h.ed->create_script("gameplay/mono"));
    REQUIRE(h.ed->open_script("gameplay/mono.luau", 1).ok());
    h.ed->set_panel_open(editor::Panel::Console, true);
    h.frames(3);
    CHECK(h.ed->panel_open(editor::Panel::ScriptEditor));
}

TEST_CASE("studio: Group puts the selection under a new parent in one undo step (ADR-1210)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Group", "Group", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Sphere);
    const scene::Entity child = ed.create_entity(editor::Primitive::Cube, a);
    s.world().get<scene::Transform>(a)->position = {2, 0, 0};
    s.world().get<scene::Transform>(b)->position = {0, 0, 4};
    s.update_transforms();
    const Uuid ia = s.uuid(a), ib = s.uuid(b), ic = s.uuid(child);
    ed.select(a, false);
    ed.select(b, true);
    ed.select(child, true); // moves with its selected parent
    const std::size_t undo_depth = ed.undo_stack().size();
    const scene::Entity g = ed.group_selected();
    REQUIRE_FALSE(g.is_null());
    CHECK(ed.undo_stack().size() == undo_depth + 1);
    CHECK(s.world().get<scene::Name>(g)->value == "Group");
    CHECK(s.parent(s.find(ia)) == g);
    CHECK(s.parent(s.find(ib)) == g);
    CHECK(s.parent(s.find(ic)) == s.find(ia));
    const math::Vec3 gp = s.world_matrix(g).transform_point({});
    CHECK(gp.x == doctest::Approx(1.0f));
    CHECK(gp.z == doctest::Approx(2.0f));
    const math::Vec3 ap = s.world_matrix(s.find(ia)).transform_point({});
    CHECK(ap.x == doctest::Approx(2.0f));
    CHECK(ap.z == doctest::Approx(0.0f));
    REQUIRE(ed.selection().size() == 1);
    CHECK(ed.selection().front() == s.uuid(g));
    h.frames(1);

    const Uuid ig = s.uuid(g);
    ed.undo();
    CHECK(s.find(ig).is_null());
    CHECK(s.parent(s.find(ia)).is_null());
    CHECK(s.parent(s.find(ib)).is_null());
    CHECK(s.world_matrix(s.find(ib)).transform_point({}).z == doctest::Approx(4.0f));
    ed.redo();
    REQUIRE_FALSE(s.find(ig).is_null());
    CHECK(s.parent(s.find(ib)) == s.find(ig));
    CHECK(s.world_matrix(s.find(ib)).transform_point({}).z == doctest::Approx(4.0f));
}

TEST_CASE("studio: batch rename numbers and rewrites the selection in one undo step (ADR-1242)") {
    using R = editor::Editor::BatchRename;
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "Crate_##"}, "Cube", 0) == "Crate_01");
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "Crate_##"}, "Cube", 11) == "Crate_12");
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "Crate_#"}, "Cube", 120) == "Crate_121"); // grows past the run
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "{name} ({n})", .start = 0, .step = 10}, "Lamp", 2) == "Lamp (20)");
    CHECK(editor::Editor::batch_rename_name(R{.find = "Cube", .replace = "Box"}, "Cube.001 Cube", 0) == "Box.001 Box");
    CHECK(editor::Editor::batch_rename_name(R{.pattern = ""}, "Same", 3) == "Same");
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "T_###", .start = -1}, "x", 0) == "T_-001");
    // Regular expressions, case-blind finding and case changes (ADR-1453).
    using RC = editor::Editor::RenameCase;
    CHECK(editor::Editor::batch_rename_name(R{.find = "^(\\w+)\\.(\\d+)$", .replace = "$1_$2", .regex = true}, "Cube.001", 0) == "Cube_001");
    CHECK(editor::Editor::batch_rename_name(R{.find = "\\d+", .replace = "", .regex = true}, "Rock12 B3", 0) == "Rock B");
    CHECK(editor::Editor::batch_rename_name(R{.find = "cube", .replace = "Box", .regex = true, .match_case = false}, "CUBE cube", 0) == "Box Box");
    CHECK(editor::Editor::batch_rename_name(R{.find = "cube", .replace = "Box", .regex = true}, "CUBE cube", 0) == "CUBE Box");
    CHECK(editor::Editor::batch_rename_name(R{.find = "cube", .replace = "Box", .match_case = false}, "Cube.001 CUBE", 0) == "Box.001 Box");
    CHECK(editor::Editor::batch_rename_name(R{.find = "(", .replace = "x", .regex = true}, "a(b", 0) == "a(b"); // invalid: unchanged
    CHECK_FALSE(editor::Editor::batch_rename_check(R{.find = "(", .regex = true}).ok());
    CHECK(editor::Editor::batch_rename_check(R{.find = "(", .regex = false}).ok());
    CHECK(editor::Editor::batch_rename_check(R{.find = "a+", .regex = true}).ok());
    CHECK(editor::Editor::batch_rename_name(R{.letter_case = RC::Lower}, "Big ROCK", 0) == "big rock");
    CHECK(editor::Editor::batch_rename_name(R{.letter_case = RC::Upper}, "Big rock", 0) == "BIG ROCK");
    CHECK(editor::Editor::batch_rename_name(R{.letter_case = RC::Title}, "old_TREE-trunk.big oak", 0) == "Old_Tree-Trunk.Big Oak");
    // The case change applies to {name} only, before the pattern adds its text and number.
    CHECK(editor::Editor::batch_rename_name(R{.pattern = "SM_{name}_##", .letter_case = RC::Lower}, "Crate", 0) == "SM_crate_01");
    // Letters outside ASCII are kept as they are.
    CHECK(editor::Editor::batch_rename_name(R{.letter_case = RC::Upper}, "café", 0) == "CAFé");

    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Rename", "Rename", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity c = ed.create_entity(editor::Primitive::Sphere);
    const Uuid ia = s.uuid(a), ib = s.uuid(b), ic = s.uuid(c);
    const std::string old_a = s.world().get<scene::Name>(a)->value, old_c = s.world().get<scene::Name>(c)->value;
    // Selected out of order: numbering still follows the Hierarchy.
    ed.select(c, false);
    ed.select(a, true);
    ed.select(b, true);
    const R r{.pattern = "Prop_##"};
    const auto preview = ed.preview_rename_selected(r);
    REQUIRE(preview.size() == 3);
    CHECK(preview[0].second == "Prop_01");
    CHECK(preview[2].first == old_c);
    const std::size_t undo_depth = ed.undo_stack().size();
    CHECK(ed.rename_selected(r) == 3);
    CHECK(ed.undo_stack().size() == undo_depth + 1);
    CHECK(s.world().get<scene::Name>(s.find(ia))->value == "Prop_01");
    CHECK(s.world().get<scene::Name>(s.find(ib))->value == "Prop_02");
    CHECK(s.world().get<scene::Name>(s.find(ic))->value == "Prop_03");
    CHECK(ed.rename_selected(r) == 0); // nothing changes, nothing recorded
    CHECK(ed.undo_stack().size() == undo_depth + 1);
    h.frames(1);
    ed.undo();
    CHECK(s.world().get<scene::Name>(s.find(ia))->value == old_a);
    CHECK(s.world().get<scene::Name>(s.find(ic))->value == old_c);
    ed.redo();
    CHECK(s.world().get<scene::Name>(s.find(ib))->value == "Prop_02");
}

TEST_CASE("studio: selection sets store and recall the selection per scene (ADR-1243)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SelSets", "SelSets", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity c = ed.create_entity(editor::Primitive::Sphere);
    const Uuid ia = s.uuid(a), ib = s.uuid(b), ic = s.uuid(c);
    CHECK(ed.selection_set_slots().empty());
    CHECK(ed.recall_selection_set(2) == 0);
    ed.select(b, false);
    ed.select(a, true);
    REQUIRE(ed.store_selection_set(2));
    ed.select(c, false);
    REQUIRE(ed.store_selection_set(5));
    CHECK(ed.selection_set_slots() == std::vector<int>{2, 5});
    CHECK(sfs::exists(h.dir / "SelSets" / ".gamut" / "selection_sets.json"));

    CHECK(ed.recall_selection_set(2) == 2);
    REQUIRE(ed.selection().size() == 2);
    CHECK(ed.selection()[0] == ib); // primary first, as stored
    CHECK(ed.selection()[1] == ia);
    CHECK(ed.recall_selection_set(5, true) == 1);
    CHECK(ed.selection().size() == 3);
    CHECK(ed.recall_selection_set(2, true) == 2); // already selected: no duplicates
    CHECK(ed.selection().size() == 3);

    // Deleted objects are skipped, not resurrected.
    ed.select(s.find(ia), false);
    ed.delete_selected();
    CHECK(ed.recall_selection_set(2) == 1);
    REQUIRE(ed.selection().size() == 1);
    CHECK(ed.selection()[0] == ib);
    ed.undo();
    CHECK(ed.recall_selection_set(2) == 2);

    // Storing an empty selection clears the slot; out-of-range slots are refused.
    ed.clear_selection();
    REQUIRE(ed.store_selection_set(5));
    CHECK(ed.selection_set_slots() == std::vector<int>{2});
    CHECK_FALSE(ed.store_selection_set(0));
    CHECK_FALSE(ed.store_selection_set(10));
    CHECK(ed.recall_selection_set(10) == 0);
    (void)ic;
}

TEST_CASE("studio: Replace Selected swaps objects for a prefab in place, in one undo step (ADR-1244)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Replace", "Replace", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(lamp, "Lamp");
    ed.rename(ed.create_entity(editor::Primitive::PointLight, lamp), "Bulb");
    const auto asset = ed.create_prefab(lamp);
    REQUIRE(asset);

    const scene::Entity shelf = ed.create_entity(editor::Primitive::Empty);
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube, shelf);
    const scene::Entity b = ed.create_entity(editor::Primitive::Sphere, shelf);
    const scene::Entity c = ed.create_entity(editor::Primitive::Cube, shelf);
    const scene::Entity under_b = ed.create_entity(editor::Primitive::Cube, b);
    s.world().get<scene::Transform>(b)->position = {1, 2, 3};
    s.world().get<scene::Transform>(b)->scale = {2, 2, 2};
    s.world().get<scene::Transform>(c)->position = {-4, 0, 0};
    s.world().get<scene::Transform>(c)->rotation = math::Quat::axis_angle({0, 1, 0}, 1.0f);
    s.update_transforms();
    const Uuid ia = s.uuid(a), ib = s.uuid(b), ic = s.uuid(c), iu = s.uuid(under_b), ishelf = s.uuid(shelf);
    ed.select(b, false);
    ed.select(c, true);
    ed.select(under_b, true); // inside b: goes with it
    const std::size_t depth = ed.undo_stack().size();
    REQUIRE(ed.replace_selected(*asset) == 2);
    CHECK(ed.undo_stack().size() == depth + 1);
    CHECK(s.find(ib).is_null());
    CHECK(s.find(ic).is_null());
    CHECK(s.find(iu).is_null());
    const auto kids = s.children(s.find(ishelf));
    REQUIRE(kids.size() == 3);
    CHECK(s.uuid(kids[0]) == ia);
    REQUIRE(ed.selection().size() == 2);
    CHECK(s.uuid(kids[1]) == ed.selection()[0]); // same Hierarchy slot as the object it replaced
    for (std::size_t i = 1; i < 3; ++i) {
        CHECK(s.world().get<scene::Name>(kids[i])->value == "Lamp");
        CHECK(s.world().has<scene::PrefabInstance>(kids[i]));
        CHECK(s.children(kids[i]).size() == 1); // the Bulb came along
    }
    const scene::Transform* t1 = s.world().get<scene::Transform>(kids[1]);
    CHECK(t1->position.y == doctest::Approx(2.0f));
    CHECK(t1->scale.x == doctest::Approx(2.0f));
    const scene::Transform* t2 = s.world().get<scene::Transform>(kids[2]);
    CHECK(t2->position.x == doctest::Approx(-4.0f));
    CHECK(t2->rotation.y == doctest::Approx(math::Quat::axis_angle({0, 1, 0}, 1.0f).y));
    const Uuid lamp1 = s.uuid(kids[1]);

    h.frames(1);
    ed.undo();
    CHECK_FALSE(s.find(ib).is_null());
    CHECK_FALSE(s.find(ic).is_null());
    CHECK_FALSE(s.find(iu).is_null());
    CHECK(s.find(lamp1).is_null());
    CHECK(s.children(s.find(ishelf)).size() == 3);
    ed.redo();
    CHECK(s.find(ib).is_null());
    CHECK_FALSE(s.find(lamp1).is_null());

    // Only models and prefabs can replace; nothing selected replaces nothing.
    ed.clear_selection();
    CHECK(ed.replace_selected(*asset) == 0);
    ed.select(s.find(ia), false);
    CHECK(ed.replace_selected(Uuid{}) == 0);
}

TEST_CASE("studio: Hide Unselected isolates the selection in Studio only (ADR-1245)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Isolate", "Isolate", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity room = ed.create_entity(editor::Primitive::Empty);
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube, room);
    const scene::Entity bulb = ed.create_entity(editor::Primitive::PointLight, lamp);
    const scene::Entity chair = ed.create_entity(editor::Primitive::Cube, room);
    const scene::Entity other = ed.create_entity(editor::Primitive::Sphere);
    ed.set_editor_hidden(lamp, true); // hidden before: isolating it shows it again
    const bool dirty = ed.dirty();
    const std::size_t depth = ed.undo_stack().size();
    ed.select(lamp, false);
    CHECK(ed.hide_unselected() >= 2);
    CHECK_FALSE(ed.is_editor_hidden(lamp));
    CHECK_FALSE(ed.is_editor_hidden(bulb)); // inside the selection
    CHECK_FALSE(ed.is_editor_hidden(room)); // an ancestor: hiding it would hide the lamp
    CHECK(ed.editor_hidden_self(chair));
    CHECK(ed.editor_hidden_self(other));
    CHECK_FALSE(ed.editor_hidden_self(room));
    CHECK(ed.hide_unselected() == 0); // already isolated
    CHECK(ed.undo_stack().size() == depth); // Studio-only: not a scene edit
    CHECK(ed.dirty() == dirty);
    ed.show_all_editor_hidden();
    CHECK_FALSE(ed.is_editor_hidden(chair));
    CHECK_FALSE(ed.is_editor_hidden(other));
    ed.clear_selection();
    CHECK(ed.hide_unselected() == 0);
    (void)s;
}

TEST_CASE("studio: Select All, Invert Selection and Select Similar respect hidden, locked and prefabs (ADR-1246)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SelAll", "SelAll", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    for (const scene::Entity e : s.roots()) ed.set_editor_hidden(e, true); // template camera and sun
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube);
    ed.rename(ed.create_entity(editor::Primitive::PointLight, lamp), "Bulb");
    const auto prefab = ed.create_prefab(lamp);
    REQUIRE(prefab);
    const scene::Entity lamp2 = ed.instantiate_prefab(*prefab);
    const scene::Entity cube = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity cube_child = ed.create_entity(editor::Primitive::Cube, cube);
    const scene::Entity sphere = ed.create_entity(editor::Primitive::Sphere);
    const scene::Entity hidden_cube = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity locked_cube = ed.create_entity(editor::Primitive::Cube);
    ed.set_editor_hidden(hidden_cube, true);
    ed.set_editor_locked(locked_cube, true);
    const auto id = [&](scene::Entity e) { return s.uuid(e); };
    const auto has = [&](scene::Entity e) { return std::ranges::find(ed.selection(), id(e)) != ed.selection().end(); };

    // Prefab instances select as one object; hidden and locked ones are left out.
    CHECK(ed.select_all() == 5);
    CHECK(has(lamp));
    CHECK(has(lamp2));
    CHECK(has(cube));
    CHECK(has(cube_child));
    CHECK(has(sphere));
    CHECK_FALSE(has(hidden_cube));
    CHECK_FALSE(has(locked_cube));

    ed.select(sphere, false);
    CHECK(ed.invert_selection() == 4);
    CHECK_FALSE(has(sphere));
    CHECK(has(cube));

    ed.select(cube, false); // a cube primitive: every pickable cube (the lamps are cubes too)
    CHECK(ed.select_similar() == 4);
    CHECK(ed.selection().front() == id(cube)); // the primary stays primary
    CHECK(has(cube_child));
    CHECK(has(lamp));
    CHECK_FALSE(has(sphere));
    CHECK_FALSE(has(hidden_cube));
    CHECK_FALSE(has(locked_cube));

    ed.select(lamp2, false); // a prefab instance: every instance of that prefab
    CHECK(ed.select_similar() == 2);
    CHECK(has(lamp));

    // Nothing is a scene edit.
    CHECK_FALSE(ed.undo_stack().next_undo() == nullptr);
    const std::size_t depth = ed.undo_stack().size();
    (void)ed.select_all();
    (void)ed.invert_selection();
    CHECK(ed.undo_stack().size() == depth);
}

TEST_CASE("studio: copy, cut and paste objects keep world placement and get new ids (ADR-1247)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Clip", "Clip", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity shelf = ed.create_entity(editor::Primitive::Empty);
    s.world().get<scene::Transform>(shelf)->position = {10, 0, 0};
    const scene::Entity lamp = ed.create_entity(editor::Primitive::Cube, shelf);
    ed.rename(lamp, "Lamp");
    s.world().get<scene::Transform>(lamp)->position = {1, 2, 0};
    const scene::Entity bulb = ed.create_entity(editor::Primitive::PointLight, lamp);
    ed.rename(bulb, "Bulb");
    const scene::Entity floor = ed.create_entity(editor::Primitive::Plane);
    s.update_transforms();
    const Uuid lamp_id = s.uuid(lamp);

    ed.select(lamp, false);
    ed.select(bulb, true); // inside the lamp: copied with it, not twice
    const std::string text = ed.copy_selected_text();
    REQUIRE_FALSE(text.empty());
    CHECK(text.find("gamut.entities") != std::string::npos);
    CHECK(ed.copy_selected() == 1);
    CHECK(ed.can_paste_entities());

    // Paste next to the floor (scene root): same world place, new ids, children along.
    ed.select(floor, false);
    const std::size_t depth = ed.undo_stack().size();
    REQUIRE(ed.paste_entities(text) == 1);
    CHECK(ed.undo_stack().size() == depth + 1);
    REQUIRE(ed.selection().size() == 1);
    const scene::Entity pasted = s.find(ed.selection()[0]);
    REQUIRE_FALSE(pasted.is_null());
    CHECK(s.uuid(pasted) != lamp_id);
    CHECK(s.parent(pasted).is_null());
    CHECK(s.world().get<scene::Name>(pasted)->value == "Lamp");
    CHECK(s.world_matrix(pasted).transform_point({}).x == doctest::Approx(11.0f));
    CHECK(s.world_matrix(pasted).transform_point({}).y == doctest::Approx(2.0f));
    const auto kids = s.children(pasted);
    REQUIRE(kids.size() == 1);
    CHECK(s.world().get<scene::Name>(kids[0])->value == "Bulb");
    CHECK(s.uuid(kids[0]) != s.uuid(bulb));
    CHECK(s.world().get<scene::Name>(s.find(lamp_id))->value == "Lamp"); // the original is untouched
    // Pasting again gives yet another copy.
    const Uuid first_copy = s.uuid(pasted);
    REQUIRE(ed.paste_entities(text) == 1);
    const Uuid second_copy = ed.selection()[0];
    CHECK(second_copy != first_copy);
    ed.undo();
    ed.undo();
    CHECK(s.find(first_copy).is_null());
    CHECK(s.find(second_copy).is_null());

    // Cut removes it in one undo step; paste puts it back under the shelf's parent (root).
    ed.select(s.find(lamp_id), false);
    CHECK(ed.cut_selected() == 1);
    CHECK(s.find(lamp_id).is_null());
    ed.clear_selection();
    REQUIRE(ed.paste_entities(text) == 1);
    const scene::Entity back = s.find(ed.selection()[0]);
    CHECK(s.world_matrix(back).transform_point({}).x == doctest::Approx(11.0f));
    ed.undo(); // paste
    ed.undo(); // cut
    CHECK_FALSE(s.find(lamp_id).is_null());

    // A part copied out of a prefab instance pastes as an ordinary object; a whole instance stays linked.
    const auto prefab = ed.create_prefab(s.find(lamp_id));
    REQUIRE(prefab);
    const scene::Entity part = s.children(s.find(lamp_id)).front();
    REQUIRE(s.world().has<scene::PrefabPart>(part));
    ed.select(part, false);
    const std::string part_text = ed.copy_selected_text();
    ed.select(floor, false);
    REQUIRE(ed.paste_entities(part_text) == 1);
    const scene::Entity loose = s.find(ed.selection()[0]);
    CHECK_FALSE(s.world().has<scene::PrefabPart>(loose));
    CHECK(scene::instance_root(s, loose).is_null());
    ed.select(s.find(lamp_id), false);
    const std::string inst_text = ed.copy_selected_text();
    ed.select(floor, false);
    REQUIRE(ed.paste_entities(inst_text) == 1);
    const scene::Entity linked = s.find(ed.selection()[0]);
    REQUIRE(s.world().has<scene::PrefabInstance>(linked));
    CHECK(s.world().get<scene::PrefabInstance>(linked)->prefab == *prefab);
    CHECK(s.world().has<scene::PrefabPart>(s.children(linked).front()));

    // Not a clipboard: nothing happens.
    CHECK(ed.paste_entities("{\"format\":\"something.else\"}") == 0);
    CHECK(ed.paste_entities("not json") == 0);
}

TEST_CASE("studio: Move to View, Align With View, Align and Distribute move the selection in one step (ADR-1248)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Align", "Align", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const auto place = [&](scene::Entity e, math::Vec3 p, float scale) {
        s.world().get<scene::Transform>(e)->position = p;
        s.world().get<scene::Transform>(e)->scale = {scale, scale, scale};
    };
    const auto pos = [&](scene::Entity e) { return s.world_matrix(e).transform_point({}); };
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity c = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity parent = ed.create_entity(editor::Primitive::Empty);
    const scene::Entity d = ed.create_entity(editor::Primitive::Cube, parent);
    place(a, {0, 0, 0}, 1);
    place(b, {3, 1, 0}, 2); // bounds x 2..4, y 0..2
    place(c, {10, 0, 0}, 1);
    place(parent, {0, 5, 0}, 1);
    place(d, {1, 0, 0}, 1); // world (1, 5, 0)
    s.update_transforms();
    using E = editor::Editor::AlignEdge;

    // Align lines the bounds up with the primary (a: -0.5..0.5); the primary stays put.
    ed.select(a, false);
    ed.select(b, true);
    const std::size_t depth = ed.undo_stack().size();
    CHECK(ed.align_selected(0, E::Min) == 2);
    CHECK(ed.undo_stack().size() == depth + 1);
    CHECK(pos(b).x == doctest::Approx(0.5f));
    CHECK(pos(a).x == doctest::Approx(0.0f));
    CHECK(ed.align_selected(1, E::Max) == 2);
    CHECK(pos(b).y == doctest::Approx(-0.5f));
    CHECK(ed.align_selected(2, E::Center) == 2);
    CHECK(pos(b).z == doctest::Approx(0.0f));
    ed.undo();
    ed.undo();
    ed.undo();
    CHECK(pos(b).x == doctest::Approx(3.0f));
    CHECK(pos(b).y == doctest::Approx(1.0f));
    ed.select(a, false);
    CHECK(ed.align_selected(0, E::Min) == 0); // one object: nothing to align with

    // Distribute: centres 0, 3 and 10 become 0, 5 and 10; a child of a parent works in world space.
    ed.select(a, false);
    ed.select(b, true);
    ed.select(c, true);
    CHECK(ed.distribute_selected(0) == 3);
    CHECK(pos(b).x == doctest::Approx(5.0f));
    CHECK(pos(c).x == doctest::Approx(10.0f));
    ed.select(a, false);
    ed.select(d, true);
    CHECK(ed.align_selected(1, E::Center) == 2);
    CHECK(pos(d).y == doctest::Approx(0.0f));
    CHECK(s.world().get<scene::Transform>(d)->position.y == doctest::Approx(-5.0f)); // local under the parent

    // Move to View: the primary goes to the focus point, the rest keep their offsets.
    ed.camera().target = {7, 8, 9};
    ed.select(a, false);
    ed.select(c, true);
    const math::Vec3 off = pos(c) - pos(a);
    CHECK(ed.move_selected_to_view() == 2);
    CHECK(pos(a).x == doctest::Approx(7.0f));
    CHECK(pos(a).y == doctest::Approx(8.0f));
    CHECK(pos(a).z == doctest::Approx(9.0f));
    CHECK((pos(c) - pos(a)).x == doctest::Approx(off.x));

    // Align With View: position and facing of the viewport camera, scale kept.
    ed.select(b, false);
    const render::Camera3D cam = ed.editor_camera().camera3d();
    CHECK(ed.align_selected_with_view() == 1);
    const math::Mat4 eye = math::inverse(cam.view);
    CHECK(pos(b).x == doctest::Approx(eye.transform_point({}).x).epsilon(1e-3));
    CHECK(pos(b).z == doctest::Approx(eye.transform_point({}).z).epsilon(1e-3));
    const math::Vec3 fwd_b = s.world_matrix(b).transform_point({0, 0, -1}) - pos(b);
    const math::Vec3 fwd_cam = eye.transform_point({0, 0, -1}) - eye.transform_point({});
    CHECK(fwd_b.x / 2.0f == doctest::Approx(fwd_cam.x).epsilon(1e-3)); // b is scaled 2
    CHECK(fwd_b.y / 2.0f == doctest::Approx(fwd_cam.y).epsilon(1e-3));
    CHECK(s.world().get<scene::Transform>(b)->scale.x == doctest::Approx(2.0f));
}

TEST_CASE("studio: Select Parent / Children walk the hierarchy and Reset Transform is one undo step (ADR-1249)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Walk", "Walk", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity root = ed.create_entity(editor::Primitive::Empty);
    const scene::Entity c1 = ed.create_entity(editor::Primitive::Cube, root);
    const scene::Entity c2 = ed.create_entity(editor::Primitive::Cube, root);
    const scene::Entity g = ed.create_entity(editor::Primitive::Cube, c1);
    const scene::Entity lone = ed.create_entity(editor::Primitive::Cube);
    const auto selected = [&](scene::Entity e) { return ed.is_selected(e); };

    // Both children step up to one shared parent; a top-level object stays.
    ed.select(c1, false);
    ed.select(c2, true);
    ed.select(lone, true);
    CHECK(ed.select_parent() == 2);
    CHECK(selected(root));
    CHECK(selected(lone));
    CHECK_FALSE(selected(c1));
    // Down one level: direct children only; a childless object stays selected.
    CHECK(ed.select_children() == 3);
    CHECK(selected(c1));
    CHECK(selected(c2));
    CHECK(selected(lone));
    CHECK_FALSE(selected(g));
    CHECK_FALSE(selected(root));
    // Whole hierarchy picks up the grandchild too.
    ed.select(root, false);
    CHECK(ed.select_children(true) == 3);
    CHECK(selected(g));
    CHECK_FALSE(selected(root));

    // Reset Transform: local identity for the top-level selection, one undo step, undoable.
    auto* t = s.world().get<scene::Transform>(c1);
    t->position = {1, 2, 3};
    t->rotation = math::Quat::axis_angle({0, 1, 0}, 1.0f);
    t->scale = {2, 2, 2};
    s.world().get<scene::Transform>(g)->position = {4, 0, 0};
    const Uuid c1_id = s.uuid(c1);
    ed.select(c1, false);
    ed.select(g, true); // nested under c1: not reset itself
    const std::size_t depth = ed.undo_stack().size();
    CHECK(ed.reset_selected_transform() == 1);
    CHECK(ed.undo_stack().size() == depth + 1);
    t = s.world().get<scene::Transform>(c1);
    CHECK(t->position.x == doctest::Approx(0.0f));
    CHECK(t->rotation.w == doctest::Approx(1.0f));
    CHECK(t->scale.y == doctest::Approx(1.0f));
    CHECK(s.world().get<scene::Transform>(g)->position.x == doctest::Approx(4.0f));
    ed.undo();
    CHECK(s.world().get<scene::Transform>(s.find(c1_id))->position.x == doctest::Approx(1.0f));
}

TEST_CASE("studio: Frame All frames every visible object and keeps the selection (ADR-1250)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "FrameAll", "FrameAll", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    for (const scene::Entity e : s.roots()) s.destroy(e);
    CHECK_FALSE(ed.frame_all()); // an empty scene leaves the camera alone
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity far = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(a)->position = {-10, 0, 0};
    s.world().get<scene::Transform>(b)->position = {10, 0, 0};
    s.world().get<scene::Transform>(far)->position = {500, 0, 0};
    s.update_transforms();
    ed.set_editor_hidden(far, true); // hidden objects do not count
    ed.select(a, false);
    REQUIRE(ed.frame_all());
    CHECK(ed.camera().target.x == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(ed.camera().distance > 20.0f);
    CHECK(ed.camera().distance < 100.0f);
    REQUIRE(ed.selection().size() == 1);
    CHECK(ed.is_selected(a));
}

TEST_CASE("studio: Select N selects what the Hierarchy search matches (ADR-1251)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SelMatch", "SelMatch", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const auto named = [&](editor::Primitive p, const char* n, scene::Entity parent = scene::kNullEntity) {
        const scene::Entity e = ed.create_entity(p, parent);
        s.world().get<scene::Name>(e)->value = n;
        return e;
    };
    const scene::Entity room = named(editor::Primitive::Empty, "Room");
    const scene::Entity l1 = named(editor::Primitive::PointLight, "Lamp A", room);
    const scene::Entity l2 = named(editor::Primitive::PointLight, "Lamp B");
    const scene::Entity locked = named(editor::Primitive::PointLight, "Lamp C");
    const scene::Entity crate = named(editor::Primitive::Cube, "Crate");
    ed.set_editor_locked(locked, true);

    ed.set_hierarchy_filter("");
    CHECK(ed.select_hierarchy_matches() == 0); // no search: nothing happens
    ed.select(crate, false);
    ed.set_hierarchy_filter("t:light lamp");
    CHECK(ed.select_hierarchy_matches() == 2); // nested and top-level; the locked one is skipped
    CHECK(ed.is_selected(l1));
    CHECK(ed.is_selected(l2));
    CHECK_FALSE(ed.is_selected(locked));
    CHECK_FALSE(ed.is_selected(crate));
    CHECK_FALSE(ed.is_selected(room));
    ed.set_hierarchy_filter("crate");
    CHECK(ed.select_hierarchy_matches(true) == 1);
    CHECK(ed.selection().size() == 3);
    ed.set_hierarchy_filter("");
}

TEST_CASE("studio: Snap to Grid rounds world positions to the move step in one undo step (ADR-1252)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SnapGrid", "SnapGrid", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity parent = ed.create_entity(editor::Primitive::Empty);
    const scene::Entity child = ed.create_entity(editor::Primitive::Cube, parent);
    const scene::Entity box = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(parent)->position = {0.3f, 0, 0};
    s.world().get<scene::Transform>(child)->position = {1.1f, 0.26f, -0.74f}; // world (1.4, .26, -.74)
    s.world().get<scene::Transform>(box)->position = {2.2f, 0, 0};
    s.world().get<scene::Transform>(box)->rotation = math::Quat::axis_angle({0, 1, 0}, 0.3f);
    s.update_transforms();
    ed.gizmo_settings().steps.translate = 0.5f;
    ed.select(child, false);
    ed.select(box, true);
    const std::size_t depth = ed.undo_stack().size();
    CHECK(ed.snap_selected_to_grid() == 2);
    CHECK(ed.undo_stack().size() == depth + 1);
    const math::Vec3 cw = s.world_matrix(child).transform_point({});
    CHECK(cw.x == doctest::Approx(1.5f));
    CHECK(cw.y == doctest::Approx(0.5f));
    CHECK(cw.z == doctest::Approx(-0.5f));
    CHECK(s.world().get<scene::Transform>(child)->position.x == doctest::Approx(1.2f)); // local under 0.3
    CHECK(s.world().get<scene::Transform>(box)->position.x == doctest::Approx(2.0f));
    CHECK(s.world().get<scene::Transform>(box)->rotation.y != doctest::Approx(0.0f)); // rotation kept
    ed.gizmo_settings().steps.translate = 0.0f;
    CHECK(ed.snap_selected_to_grid() == 0);
    ed.gizmo_settings().steps.translate = 0.5f;
}

TEST_CASE("studio: Alt+Left / Alt+Right step through earlier selections (ADR-1253)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "SelHist", "SelHist", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity c = ed.create_entity(editor::Primitive::Cube);
    const auto only = [&](scene::Entity e) { return ed.selection().size() == 1 && ed.is_selected(e); };
    ed.select(a, false);
    ed.note_selection_history();
    ed.select(b, false);
    ed.select(c, true); // {b, c} in the same frame is one entry
    ed.note_selection_history();
    ed.select(c, false);
    h.frames(1); // Studio notes the change itself
    CHECK_FALSE(ed.can_step_selection_history(true));

    REQUIRE(ed.selection_history_step(false));
    CHECK(ed.selection().size() == 2);
    REQUIRE(ed.selection_history_step(false));
    CHECK(only(a));
    CHECK_FALSE(ed.selection_history_step(false)); // the start of the history
    h.frames(1); // stepping is not itself recorded
    REQUIRE(ed.selection_history_step(true));
    CHECK(ed.selection().size() == 2);
    REQUIRE(ed.selection_history_step(true));
    CHECK(only(c));
    CHECK_FALSE(ed.selection_history_step(true));

    // A new selection ends the forward branch; deleted objects drop out of old entries.
    REQUIRE(ed.selection_history_step(false)); // {b, c}
    ed.select(a, false);
    ed.note_selection_history();
    CHECK_FALSE(ed.can_step_selection_history(true));
    ed.select(b, false);
    ed.delete_selected();
    ed.note_selection_history();
    ed.select(a, false);
    ed.note_selection_history();
    // Back: {b} is gone, so the step lands on {b, c} minus b.
    while (ed.selection_history_step(false))
        if (only(c)) break;
    CHECK(only(c));
}

TEST_CASE("studio: a copied component pastes onto every selected object in one undo step (ADR-1254)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "PasteAll", "PasteAll", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity src = ed.create_entity(editor::Primitive::PointLight);
    const scene::Entity l2 = ed.create_entity(editor::Primitive::PointLight);
    const scene::Entity cube = ed.create_entity(editor::Primitive::Cube); // no light yet: gets one
    s.world().get<scene::LightComponent>(src)->intensity = 7.5f;
    REQUIRE(ed.copy_component(src, "Light"));
    ed.select(l2, false);
    ed.select(cube, true);
    const std::size_t depth = ed.undo_stack().size();
    REQUIRE(ed.paste_component_to_selection().ok());
    CHECK(ed.undo_stack().size() == depth + 1);
    CHECK(s.world().get<scene::LightComponent>(l2)->intensity == doctest::Approx(7.5f));
    REQUIRE(s.world().has<scene::LightComponent>(cube));
    CHECK(s.world().get<scene::LightComponent>(cube)->intensity == doctest::Approx(7.5f));
    ed.undo();
    CHECK(s.world().get<scene::LightComponent>(s.find(ed.selection()[0]))->intensity != doctest::Approx(7.5f));
    ed.clear_selection();
    CHECK_FALSE(ed.paste_component_to_selection().ok());
}

TEST_CASE("studio: duplicating moved copies repeats the offset (ADR-1255)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "RepeatDup", "RepeatDup", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const auto x_of = [&](std::size_t i) { return s.world().get<scene::Transform>(s.find(ed.selection()[i]))->position.x; };
    const scene::Entity post = ed.create_entity(editor::Primitive::Cube);
    ed.select(post, false);
    ed.duplicate_selected();
    CHECK(x_of(0) == doctest::Approx(0.0f)); // a plain duplicate sits on the original
    CHECK(s.world().get<scene::Name>(s.find(ed.selection()[0]))->value != s.world().get<scene::Name>(post)->value);
    s.world().get<scene::Transform>(s.find(ed.selection()[0]))->position.x = 2.0f; // the user moves it
    ed.duplicate_selected();
    CHECK(x_of(0) == doctest::Approx(4.0f));
    ed.duplicate_selected();
    CHECK(x_of(0) == doctest::Approx(6.0f));
    // Selecting something else breaks the chain: back to a plain duplicate.
    ed.select(post, false);
    ed.duplicate_selected();
    CHECK(x_of(0) == doctest::Approx(0.0f));
    // Undo removes one copy at a time.
    const std::size_t before = s.roots().size();
    ed.undo();
    CHECK(s.roots().size() == before - 1);
}

TEST_CASE("studio hierarchy: rows scrolled out of view are not built (ADR-1256)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    ImGui::SetCurrentContext(h.ui->imgui());
    REQUIRE(h.ed->create_project(h.dir / "BigTree", "BigTree", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity folder = s.create("Folder");
    scene::Entity last;
    for (int i = 0; i < 2000; ++i) last = s.create("Crate " + std::to_string(i), i % 2 ? folder : scene::kNullEntity);
    h.frames(2);
    const std::size_t rows = ed.hierarchy_rows();
    CHECK(rows >= 1000); // top-level rows (and the open folder's) are all counted
    CHECK(ed.hierarchy_rows_drawn() > 0);
    CHECK(ed.hierarchy_rows_drawn() < 200); // only what fits in the panel is built
    // Selecting the last object scrolls to it: it is built, and the rest stay cheap.
    ed.select(last, false);
    h.frames(3);
    CHECK(ed.hierarchy_rows() == rows);
    CHECK(ed.hierarchy_rows_drawn() < 200);
}

TEST_CASE("studio: the Assets panel builds only the tiles and rows in view (ADR-1257)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "ManyAssets", "ManyAssets", "empty").ok());
    const sfs::path dir = h.dir / "ManyAssets" / "assets" / "scripts";
    sfs::create_directories(dir);
    for (int i = 0; i < 600; ++i) std::ofstream(dir / ("s" + std::to_string(i) + ".luau")) << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    REQUIRE(h.ed->wait_for_imports());
    REQUIRE(h.ed->assets()->records().size() >= 600);
    h.ed->show_panel(editor::Panel::Assets);
    h.frames(3);
    CHECK(h.ed->asset_items_drawn() > 0);
    CHECK(h.ed->asset_items_drawn() < 300);
}

TEST_CASE("studio: tag: in the Hierarchy search finds and selects tagged objects (ADR-1258)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "TagSearch", "TagSearch", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity orc = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity imp = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity box = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Name>(orc)->value = "Orc";
    s.world().get<scene::Name>(imp)->value = "Imp";
    s.world().add<gameplay::TagsComponent>(orc, gameplay::TagsComponent{"Enemy Status.Burning"});
    s.world().add<gameplay::TagsComponent>(imp, gameplay::TagsComponent{"enemy"});
    s.world().add<gameplay::TagsComponent>(box, gameplay::TagsComponent{"EnemySpawner"});
    ed.set_hierarchy_filter("tag:Enemy");
    CHECK(ed.select_hierarchy_matches() == 2); // case-insensitive; EnemySpawner is another tag
    CHECK(ed.is_selected(orc));
    CHECK(ed.is_selected(imp));
    CHECK_FALSE(ed.is_selected(box));
    ed.set_hierarchy_filter("tag:status"); // hierarchical: Status.Burning
    CHECK(ed.select_hierarchy_matches() == 1);
    CHECK(ed.is_selected(orc));
    ed.set_hierarchy_filter("tag:enemy imp"); // combined with a name
    CHECK(ed.select_hierarchy_matches() == 1);
    CHECK(ed.is_selected(imp));
    ed.set_hierarchy_filter("tag:");
    CHECK(ed.select_hierarchy_matches() == 3); // anything tagged
    ed.set_hierarchy_filter("");
}

TEST_CASE("studio: the status bar measures the selection's size and a pair's distance (ADR-1259)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Measure", "Measure", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Transform>(a)->position = {0, 0, 0};
    s.world().get<scene::Transform>(b)->position = {3, 4, 0};
    s.world().get<scene::Transform>(b)->scale = {2, 2, 2};
    s.update_transforms();
    ed.clear_selection();
    CHECK(ed.selection_measure_label().empty());
    ed.select(b, false);
    auto m = ed.measure_selection();
    REQUIRE(m.measured);
    CHECK(m.size.x == doctest::Approx(2.0f));
    CHECK_FALSE(m.pair);
    CHECK(ed.selection_measure_label() == "2.00 x 2.00 x 2.00 m");
    ed.select(a, false);
    ed.select(b, true);
    m = ed.measure_selection();
    REQUIRE(m.pair);
    CHECK(m.distance == doctest::Approx(5.0f));
    CHECK(m.size.x == doctest::Approx(4.5f)); // -0.5 .. 4
    CHECK(ed.selection_measure_label().find("5.00 m apart") != std::string::npos);
    h.frames(1); // drawn in the status bar
}

TEST_CASE("editor: duplicate names count up and stay unique among siblings (ADR-1260)") {
    std::vector<std::string> names;
    const auto taken = [&](std::string_view n) { return std::ranges::find(names, n) != names.end(); };
    CHECK(editor::next_copy_name("Crate_01", taken) == "Crate_02");
    CHECK(editor::next_copy_name("Crate_09", taken) == "Crate_10");
    CHECK(editor::next_copy_name("Wall7", taken) == "Wall8");
    CHECK(editor::next_copy_name("Lamp", taken) == "Lamp (1)");
    CHECK(editor::next_copy_name("Lamp (1)", taken) == "Lamp (2)");
    CHECK(editor::next_copy_name("", taken) == " (1)");
    names = {"Crate_02", "Crate_03"};
    CHECK(editor::next_copy_name("Crate_01", taken) == "Crate_04");
    names = {"Lamp (1)"};
    CHECK(editor::next_copy_name("Lamp", taken) == "Lamp (2)");
}

TEST_CASE("studio: inline rename in the Hierarchy commits one undo step (ADR-1261)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "InlineRename", "InlineRename", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity e = ed.create_entity(editor::Primitive::Cube);
    const std::string old = s.world().get<scene::Name>(e)->value;
    ed.select(e, false);
    ed.begin_inline_rename(e);
    REQUIRE(ed.inline_renaming());
    CHECK(ed.inline_rename_text() == old);
    h.frames(2); // the row draws a text field
    ed.inline_rename_text() = "  Door  ";
    const std::size_t depth = ed.undo_stack().size();
    ed.commit_inline_rename();
    CHECK_FALSE(ed.inline_renaming());
    CHECK(s.world().get<scene::Name>(e)->value == "Door"); // trimmed
    CHECK(ed.undo_stack().size() == depth + 1);
    // Escape cancels; an empty name changes nothing.
    ed.begin_inline_rename(e);
    ed.inline_rename_text() = "Nope";
    ed.cancel_inline_rename();
    CHECK(s.world().get<scene::Name>(e)->value == "Door");
    ed.begin_inline_rename(e);
    ed.inline_rename_text() = "   ";
    ed.commit_inline_rename();
    CHECK(s.world().get<scene::Name>(e)->value == "Door");
    CHECK(ed.undo_stack().size() == depth + 1);
    ed.undo();
    CHECK(s.world().get<scene::Name>(s.find(ed.selection()[0]))->value == old);
}

TEST_CASE("studio: Show Asset in Assets finds an object's asset through filters (ADR-1262)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "ShowAsset", "ShowAsset", "empty").ok());
    const sfs::path dir = h.dir / "ShowAsset" / "assets" / "scripts" / "ai";
    sfs::create_directories(dir);
    for (int i = 0; i < 300; ++i) std::ofstream(dir / ("b" + std::to_string(i) + ".luau")) << "return {}\n";
    REQUIRE(h.ed->reimport_assets().ok());
    REQUIRE(h.ed->wait_for_imports());
    auto& ed = *h.ed;
    const assets::AssetRecord* rec = ed.assets()->find_path("scripts/ai/b299.luau");
    REQUIRE(rec);
    const Uuid want = rec->uuid;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity e = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity bare = ed.create_entity(editor::Primitive::Empty);
    s.world().add<script::ScriptComponent>(e, script::ScriptComponent{"scripts/ai/b299.luau"});
    CHECK(ed.entity_source_asset(bare).is_nil());
    CHECK(ed.entity_source_asset(e).is_nil() == false); // the cube's built-in mesh has no asset: the script wins
    CHECK(ed.entity_source_asset(e) == want);
    ed.set_asset_folder("textures");
    ed.show_panel(editor::Panel::Assets);
    h.frames(2);
    REQUIRE(ed.show_asset_in_assets(want));
    CHECK(ed.asset_folder() == "scripts/ai");
    CHECK(ed.focused_asset() == want);
    CHECK(ed.asset_selected(want));
    h.frames(3); // scrolled to and drawn
    CHECK_FALSE(ed.show_asset_in_assets(Uuid::generate()));
}

TEST_CASE("studio: Ctrl+L locks and unlocks the selection in Studio (ADR-1263)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "LockSel", "LockSel", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    const scene::Entity b = ed.create_entity(editor::Primitive::Cube);
    ed.clear_selection(); // new objects are selected
    CHECK(ed.toggle_lock_selected() == 0);
    ed.select(a);
    CHECK(ed.toggle_lock_selected() == 1);
    CHECK(ed.editor_locked_self(a));
    ed.select(a);
    ed.select(b, true);
    CHECK(ed.toggle_lock_selected() == 1); // not all locked: locks b too
    CHECK(ed.editor_locked_self(b));
    CHECK(ed.toggle_lock_selected() == 2); // all locked: unlocks both
    CHECK_FALSE(ed.editor_locked_self(a));
    CHECK_FALSE(ed.editor_locked_self(b));
    CHECK(ed.shortcuts().label(editor::ShortcutAction::ToggleLockSelected) == "Ctrl+L");
}

TEST_CASE("studio: pasted copies get a unique name next to their siblings (ADR-1264)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "PasteName", "PasteName", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    scene::Scene& s = ed.edit_scene();
    const scene::Entity a = ed.create_entity(editor::Primitive::Cube);
    s.world().get<scene::Name>(a)->value = "Crate_01";
    ed.select(a);
    const std::string clip = ed.copy_selected_text();
    REQUIRE(ed.paste_entities(clip) == 1);
    const scene::Entity p1 = s.find(ed.selection().front());
    CHECK(s.world().get<scene::Name>(p1)->value == "Crate_02");
    REQUIRE(ed.paste_entities(clip) == 1);
    CHECK(s.world().get<scene::Name>(s.find(ed.selection().front()))->value == "Crate_03");
    s.world().get<scene::Name>(a)->value = "Unique";
    ed.select(a);
    const std::string clip2 = ed.copy_selected_text();
    s.destroy(a);
    REQUIRE(ed.paste_entities(clip2) == 1);
    CHECK(s.world().get<scene::Name>(s.find(ed.selection().front()))->value == "Unique"); // no clash: kept
}

TEST_CASE("studio: each project remembers its own panels and docking (ADR-1211)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "LayoutA", "LayoutA", "empty").ok());
    h.frames(2);
    REQUIRE(h.ed->panel_open(editor::Panel::Console));
    h.ed->set_panel_open(editor::Panel::Console, false);
    h.frames(2);
    h.ed->close_project();
    const auto file = h.dir / "LayoutA" / ".gamut" / "workspace.json";
    REQUIRE(sfs::exists(file));
    {
        auto text = fs::read_text(file);
        REQUIRE(text);
        auto doc = json::parse(text.value());
        REQUIRE(doc);
        CHECK_FALSE(doc.value()["ini"].as_string_or("").empty());
        bool console = false;
        const json::Value& ps = doc.value()["panels"];
        for (std::size_t i = 0; i < ps.size(); ++i) console |= ps[i].as_string_or("") == "Console";
        CHECK_FALSE(console);
    }

    // Another project keeps its own panels; reopening the first brings its workspace back.
    REQUIRE(h.ed->create_project(h.dir / "LayoutB", "LayoutB", "empty").ok());
    h.frames(2);
    h.ed->set_panel_open(editor::Panel::Console, true);
    h.frames(1);
    h.ed->close_project();
    REQUIRE(h.ed->open_project(h.dir / "LayoutA").ok());
    h.frames(2);
    CHECK_FALSE(h.ed->panel_open(editor::Panel::Console));
    h.ed->close_project();
    REQUIRE(h.ed->open_project(h.dir / "LayoutB").ok());
    h.frames(2);
    CHECK(h.ed->panel_open(editor::Panel::Console));
}

TEST_CASE("studio: File > Open Recent lists this project's scenes and asks before dropping edits (ADR-1214)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Recent", "Recent", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const std::string first = ed.scene_path();
    REQUIRE_FALSE(first.empty());
    REQUIRE(ed.save_scene_as("scenes/second").ok());
    REQUIRE(ed.recent_scenes().size() >= 1);
    CHECK(ed.recent_scenes().front() == "scenes/second.vscene");

    // Opening the first scene again moves it to the top without a duplicate.
    CHECK_FALSE(ed.request_open_scene(first));
    CHECK(ed.scene_path() == first);
    REQUIRE(ed.recent_scenes().size() == 2);
    CHECK(ed.recent_scenes()[0] == first);
    CHECK(ed.recent_scenes()[1] == "scenes/second.vscene");

    // With unsaved edits the menus ask first instead of dropping them.
    (void)ed.create_entity(editor::Primitive::Cube);
    REQUIRE(ed.dirty());
    CHECK(ed.request_open_scene("scenes/second.vscene"));
    CHECK(ed.open_scene_pending());
    CHECK(ed.scene_path() == first);
    h.frames(2); // the Unsaved Changes prompt draws

    // The list belongs to the project and survives closing and reopening it.
    ed.undo();
    h.frames(1);
    ed.close_project();
    REQUIRE(ed.open_project(h.dir / "Recent").ok());
    h.frames(2);
    REQUIRE(ed.recent_scenes().size() == 2);
    CHECK(ed.recent_scenes()[1] == "scenes/second.vscene");
}

TEST_CASE("studio device simulator: devices of your own play with their size and safe area (ADR-1215)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MyDevice", "MyDevice", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const std::size_t builtin = std::size(editor::kGameViewSizes);
    CHECK(ed.game_view_size_count() == builtin);
    CHECK_FALSE(ed.add_custom_device({}));          // no name
    editor::CustomDevice d;
    d.name = "  Fold Inner  ";
    d.width = 1812;
    d.height = 2176;
    d.pixel_ratio = 2.5f;
    d.portrait = {0, 90, 0, 40};
    d.landscape = {90, 0, 0, 40};
    d.corner_radius = 60;
    const auto index = ed.add_custom_device(d);
    REQUIRE(index);
    CHECK(*index == builtin);
    CHECK(ed.custom_devices().front().name == "Fold Inner"); // trimmed
    CHECK(ed.game_view_size_count() == builtin + 1);

    ed.set_game_view_size(*index);
    REQUIRE(ed.game_view_device());
    CHECK(std::string(ed.game_view_device()->name) == "Fold Inner");
    ed.play();
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 1812);
    CHECK(ed.viewport_texture_height() == 2176);
    CHECK(gameui::safe_insets(ed.active_scene()).top == doctest::Approx(90.0f));
    ed.set_game_view_landscape(true);
    h.frames(3);
    CHECK(ed.viewport_texture_width() == 2176);
    CHECK(gameui::safe_insets(ed.active_scene()).left == doctest::Approx(90.0f));
    ed.stop();
    ed.set_game_view_landscape(false);
    h.frames(2);

    // Saving under the same name replaces it; the device and the selection are in the preferences.
    d.name = "Fold Inner";
    d.width = 1800;
    REQUIRE(ed.add_custom_device(d) == std::optional<std::size_t>(builtin));
    CHECK(ed.custom_devices().size() == 1);
    auto text = fs::read_text(ed.preferences_file());
    REQUIRE(text);
    CHECK(text.value().find("custom_devices") != std::string::npos);
    CHECK(text.value().find("Fold Inner") != std::string::npos);

    // Removing the selected device falls back to the free size.
    CHECK(ed.remove_custom_device(0));
    CHECK(ed.game_view_size() == 0);
    CHECK(ed.game_view_size_count() == builtin);
    CHECK_FALSE(ed.remove_custom_device(0));
}
