// SPDX-License-Identifier: Apache-2.0
// Gamut Studio 2 (ADR-0450..0455): workspace bar, experience levels, the redesigned Inspector and
// the Place, Systems, Environment, Audio Mixer, World and Character Creator panels.
#include "../render/gpu_fixture.hpp"
#include "gamut/editor/editor.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/ui/ui.hpp"

#include <imgui.h>
#include <imgui_internal.h>


#include <filesystem>

using namespace gamut;
using gamut::test::gpu;
namespace sfs = std::filesystem;

namespace {

struct Studio2 {
    std::unique_ptr<ui::UiContext> ui;
    std::unique_ptr<editor::Editor> ed;
    sfs::path dir;
    static constexpr std::uint32_t W = 1600, H = 900;

    bool init() {
        auto& ctx = *gpu().ctx;
        dir = sfs::temp_directory_path() / ("gamut_s2_" + Uuid::generate().to_string().substr(0, 8));
        sfs::create_directories(dir);
        auto u = ui::UiContext::create(ctx, rhi::Format::RGBA8_UNORM, nullptr, nullptr);
        if (!u) return false;
        ui = std::move(u).value();
        editor::EditorOptions o;
        o.recent_file = dir / "recent.json";
        o.default_project_dir = dir;
        o.diagnostics_dir = dir / "diagnostics";
        auto e = editor::Editor::create(ctx, *ui, nullptr, nullptr, o);
        if (!e) return false;
        ed = std::move(e).value();
        ed->set_viewport_size_override(320, 180);
        return true;
    }
    void frames(int n) {
        auto& dev = gpu().ctx->device();
        for (int i = 0; i < n; ++i) {
            ui->new_frame(1.0f / 60.0f, {static_cast<float>(W), static_cast<float>(H)});
            ed->frame(1.0f / 60.0f);
            auto cmd = dev.begin_commands();
            REQUIRE(ed->render(cmd).ok());
            REQUIRE(ui->prepare(cmd).ok());
            cmd.submit_and_wait();
        }
    }
    [[nodiscard]] static bool active(const char* name) {
        ImGuiWindow* w = ImGui::FindWindowByName(name);
        return w && w->Active;
    }
    ~Studio2() {
        ed.reset();
        ui.reset();
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
};

constexpr editor::Panel kNewPanels[] = {editor::Panel::Place,      editor::Panel::Systems,    editor::Panel::Environment,
                                        editor::Panel::AudioMixer, editor::Panel::World,      editor::Panel::CharacterCreator};

} // namespace

TEST_CASE("studio 2: the workspace bar, every new panel and every experience level draw") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio2 h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Proj", "Proj", "3d").ok());
    ImGui::SetCurrentContext(h.ui->imgui());
    h.frames(3);
    CHECK_FALSE(Studio2::active("##workspacebar")); // the tabs live in the menu bar now (ADR-2619)
    CHECK(Studio2::active("##toolbar"));
    CHECK(Studio2::active("##statusbar"));

    // Workspace tabs cover the layout presets, including the four new ones.
    const auto tabs = editor::workspace_tabs();
    CHECK(tabs.size() >= 9);
    for (const auto& t : tabs) {
        h.ed->apply_layout(t.layout);
        h.frames(2);
        CHECK(h.ed->panel_open(editor::Panel::Viewport));
    }

    for (const editor::Panel p : kNewPanels) {
        CAPTURE(editor::panel_title(p));
        h.ed->show_panel(p);
        h.frames(3);
        CHECK(h.ed->panel_open(p));
        CHECK(Studio2::active(editor::panel_title(p)));
    }
    for (int x = 0; x < static_cast<int>(editor::Experience::Count); ++x) {
        h.ed->set_experience(static_cast<editor::Experience>(x));
        h.frames(2);
        CHECK(h.ed->experience() == static_cast<editor::Experience>(x));
        for (const editor::Panel p : kNewPanels) CHECK(Studio2::active(editor::panel_title(p)));
    }
}

TEST_CASE("studio 2: the Environment panel edits the scene's Environment and the Inspector filter narrows components") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio2 h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Proj", "Proj", "3d").ok());
    ImGui::SetCurrentContext(h.ui->imgui());
    h.ed->show_panel(editor::Panel::Environment);
    h.ed->show_panel(editor::Panel::Inspector);
    h.frames(3);

    scene::Scene& s = h.ed->active_scene();
    scene::Entity env;
    s.world().each<gameplay::EnvironmentComponent>([&](scene::Entity e, const gameplay::EnvironmentComponent&) {
        if (env.is_null()) env = e;
    });
    if (env.is_null()) {
        env = h.ed->create_entity(editor::Primitive::Empty);
        REQUIRE(h.ed->add_component(env, "Environment"));
    }
    h.ed->select(env);
    for (const char* f : {"", "fog", "bloom", "Rendering", "no such thing"}) {
        h.ed->set_inspector_filter(f);
        h.frames(2);
        CHECK(h.ed->inspector_filter() == f);
    }
    h.ed->set_inspector_filter("");
    h.ed->set_experience(editor::Experience::Expert);
    h.frames(3);
    CHECK(Studio2::active(editor::panel_title(editor::Panel::Environment)));
}

TEST_CASE("studio2: the Audio Mixer saves its mix to gamut.project and keeps it across Play") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Studio2 h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "MixProj", "MixProj", "3d").ok());
    audio::AudioEngine* a = h.ed->audio();
    if (!a) return; // audio unavailable on this machine
    a->set_bus_volume(audio::Bus::Music, 0.5f);
    a->set_bus_reverb_send(audio::Bus::Sfx, 0.4f);
    a->set_bus_ducking(audio::Bus::Music, {.enabled = true, .trigger = audio::Bus::Voice});
    REQUIRE(h.ed->save_audio_mix_to_project().ok());

    auto reopened = project::Project::open(h.dir / "MixProj");
    REQUIRE(reopened.ok());
    const json::Value* saved = reopened->settings().extra.find("audio");
    REQUIRE(saved != nullptr);
    auto mix = audio::mix_from_json(*saved);
    REQUIRE(mix.ok());
    CHECK(mix->buses[static_cast<std::size_t>(audio::Bus::Music)].volume == doctest::Approx(0.5f));
    CHECK(mix->buses[static_cast<std::size_t>(audio::Bus::Music)].duck.enabled);

    ImGui::SetCurrentContext(h.ui->imgui());
    h.ed->play();
    h.frames(2);
    CHECK(a->bus_ducking(audio::Bus::Music).enabled); // stop_all on Play kept the mix (sends follow reverb zones in play)
    h.ed->stop();
    CHECK(a->bus_ducking(audio::Bus::Music).enabled);
    CHECK(a->bus_reverb_send(audio::Bus::Sfx) == doctest::Approx(0.4f));
}
