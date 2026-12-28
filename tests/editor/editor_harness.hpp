// SPDX-License-Identifier: Apache-2.0
// The headless editor harness shared by editor_tests.cpp and editor_b_tests.cpp (ADR-1475).
#pragma once
#include "../render/gpu_fixture.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/editor/editor.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/ui/ui.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace gamut::test::editor_harness {


inline std::filesystem::path temp_dir(const char* tag) {
    return std::filesystem::temp_directory_path() / (std::string("gamut_ed_") + tag + "_" + Uuid::generate().to_string().substr(0, 8));
}

// Entities that are saved with the scene: generated content (tree meshes, ADR-0243) is rebuilt
// on the next frame and not part of what is autosaved or recovered.
inline std::size_t saved_entities(scene::Scene& s) { return s.world().alive_count() - s.world().count<scene::TransientComponent>(); }

struct Harness {
    std::unique_ptr<ui::UiContext> ui;
    std::unique_ptr<editor::Editor> ed;
    std::filesystem::path dir;
    static constexpr std::uint32_t W = 1280, H = 720, VW = 480, VH = 270;

    bool init() {
        auto& ctx = *gpu().ctx;
        dir = temp_dir("h");
        std::filesystem::create_directories(dir);
        auto u = ui::UiContext::create(ctx, rhi::Format::RGBA8_UNORM, nullptr, nullptr);
        if (!u) return false;
        ui = std::move(u).value();
        editor::EditorOptions o;
        o.recent_file = dir / "recent.json";
        o.default_project_dir = dir;
        auto e = editor::Editor::create(ctx, *ui, nullptr, nullptr, o);
        if (!e) return false;
        ed = std::move(e).value();
        ed->set_viewport_size_override(VW, VH);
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
    std::vector<std::uint8_t> viewport() {
        auto px = gpu().ctx->device().read_texture(ed->viewport_texture());
        REQUIRE(px.ok());
        return std::move(px).value();
    }
    ~Harness() {
        ed.reset();
        ui.reset();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

// Largest absolute channel difference.
inline int diff(std::uint32_t a, std::uint32_t b) {
    int m = 0;
    for (int c = 0; c < 3; ++c) m = std::max(m, std::abs(int(channel(a, c)) - int(channel(b, c))));
    return m;
}

} // namespace gamut::test::editor_harness
