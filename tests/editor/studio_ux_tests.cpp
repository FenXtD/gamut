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

#include "studio_fixture.hpp"

using gamut::test::studio_fixture::Studio;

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

TEST_CASE("studio texture preview: the import workers encode the shipped textures, not the viewport (ADR-2610)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "PreviewWarm", "PreviewWarm", "3d").ok());
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(2)));
    h.frames(2);
    REQUIRE(h.ed->import_queue());

    // Turning the preview on queues the project; the workers derive every shipped texture before
    // the viewport (which only draws in h.frames) asks for one.
    REQUIRE(h.ed->set_texture_preview("desktop").ok());
    REQUIRE(h.ed->wait_for_imports(std::chrono::minutes(5)));
    const auto warm = h.ed->shipped_textures()->stats();
    MESSAGE("workers: " << warm.assets << " assets, " << warm.encoded << " encoded, " << warm.cached << " from the cache");
    CHECK(warm.assets > 0);
    CHECK(warm.encoded > 0); // the template's material textures are block-compressed for desktop

    // The viewport reloads every texture through the preview: each lookup is answered from what
    // the workers resolved, so nothing is encoded (or even looked up again) on the main thread.
    h.frames(4);
    const auto drawn = h.ed->shipped_textures()->stats();
    CHECK(drawn.encoded == warm.encoded);
    CHECK(drawn.assets == warm.assets);

    // Off clears the hook: later imports do no preview work.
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
    const std::uint64_t shipped = r.cooked_bytes_out;
    h.frames(2); // the dialog shows the result

    // Over the project's texture budget the export stops; Advanced > "Export even over the
    // texture budget" turns it into a warning (ADR-2499).
    REQUIRE(shipped > 0);
    h.ed->project()->settings().texture_budget_mb = static_cast<double>(shipped) / 2e6;
    REQUIRE(h.ed->project()->save().ok());
    REQUIRE(h.ed->start_export(out, "Tiny").ok());
    h.ed->wait_for_export();
    CHECK_FALSE(h.ed->last_export().has_value());
    CHECK(h.ed->export_error().find("texture budget") != std::string::npos);
    h.ed->export_settings().allow_over_texture_budget = true;
    REQUIRE(h.ed->start_export(out, "Tiny").ok());
    h.ed->wait_for_export();
    REQUIRE_MESSAGE(h.ed->last_export().has_value(), h.ed->export_error());
    CHECK(h.ed->last_export()->over_texture_budget);
    h.ed->export_settings().allow_over_texture_budget = false;
    h.ed->project()->settings().texture_budget_mb = 0.0;
    REQUIRE(h.ed->project()->save().ok());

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
    // Smart-object nodes (ADR-2683): a sit-down reservation and its release; no activity is a problem.
    ai::Node reserve = editor::bt_default_node(NodeType::ReserveObject);
    CHECK(editor::bt_node_summary(reserve) == "spot = sit within 8 m");
    CHECK(editor::bt_node_summary(editor::bt_default_node(NodeType::ReleaseObject)) == "release spot");
    editor::BehaviorTreeDocument so;
    auto node = so.add_child(0, NodeType::ReserveObject);
    REQUIRE(node.ok());
    CHECK(so.validate().empty());
    so.begin_edit("Activity");
    so.mutable_node(*node).activity.clear();
    so.end_edit();
    CHECK(so.node_problem(*node) == "needs an activity");
}
