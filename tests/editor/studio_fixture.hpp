// SPDX-License-Identifier: Apache-2.0
// The headless Studio fixture shared by the studio_ux*_tests.cpp files (ADR-1475).
#pragma once
#include "../render/gpu_fixture.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/editor/editor.hpp"
#include "gamut/ui/ui.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>

namespace gamut::test::studio_fixture {


struct Studio {
    std::unique_ptr<ui::UiContext> ui;
    std::unique_ptr<editor::Editor> ed;
    std::filesystem::path dir;
    static constexpr std::uint32_t W = 1280, H = 720;

    bool init(const std::filesystem::path& samples_dir = {}, bool previous_crash = false,
              const std::function<void(editor::EditorOptions&)>& tweak = {}) {
        auto& ctx = *gpu().ctx;
        dir = std::filesystem::temp_directory_path() / ("gamut_ux_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(dir);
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
        std::filesystem::remove_all(dir, ec);
    }
};

} // namespace gamut::test::studio_fixture
