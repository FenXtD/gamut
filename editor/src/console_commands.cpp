// SPDX-License-Identifier: Apache-2.0
// Console variables and commands in the Studio (ADR-0512): the Console's input line
// runs `name`, `name value` and commands such as `play` or `stats` against a per-Studio
// cvar::Registry whose variables mirror Studio settings (quality, interface size, time scale...).
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/log.hpp"
#include "gamut/render/scene_renderer.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <charconv>
#include <format>

namespace gamut::editor {

namespace tk = ui::tokens;

namespace {
Result<std::string> ok_text(std::string s) { return s; }
} // namespace

void Editor::register_console_vars() {
    cvar::Registry& r = cvars_;
    std::vector<std::string> tiers;
    for (const auto t : {render::QualityTier::Low, render::QualityTier::Medium, render::QualityTier::High, render::QualityTier::Ultra})
        tiers.emplace_back(render::quality_tier_name(t));
    (void)r.add_string("r.quality", std::string(render::quality_tier_name(quality_)), "Rendering quality of the project",
                       tiers);
    r.on_change("r.quality", [this](const cvar::Var& v) {
        if (const auto t = render::parse_quality_tier(v.get_string()); t && *t != quality_)
            if (auto st = set_quality(*t); !st.ok()) notify("could not change quality: " + st.error().message, true);
    });
    (void)r.add_float("editor.ui_scale", ui_scale_, "Studio interface size (1 = normal)", kMinUiScale, kMaxUiScale);
    r.on_change("editor.ui_scale", [this](const cvar::Var& v) { set_ui_scale(v.get_float()); });
    (void)r.add_float("editor.autosave_seconds", autosave_seconds_, "Autosave interval for unsaved edits (0 = off)", 0, 3600);
    r.on_change("editor.autosave_seconds", [this](const cvar::Var& v) {
        if (std::abs(v.get_float() - autosave_seconds_) > 1e-3f) set_autosave_preference(v.get_float());
    });
    (void)r.add_string("editor.redraw", redraw_mode_name(redraw_mode_), "Redraw when_needed or always", {"when_needed", "always"});
    r.on_change("editor.redraw", [this](const cvar::Var& v) {
        RedrawMode m{};
        if (parse_redraw_mode(v.get_string().c_str(), m)) set_redraw_mode(m);
    });
    (void)r.add_string("editor.experience", experience_name(experience_), "How much the Studio shows",
                       {"Guided", "Creator", "Expert"});
    r.on_change("editor.experience", [this](const cvar::Var& v) {
        for (int i = 0; i < static_cast<int>(Experience::Count); ++i)
            if (v.get_string() == experience_name(static_cast<Experience>(i))) set_experience(static_cast<Experience>(i));
    });
    (void)r.add_float("game.time_scale", play_time_scale_, "Speed of the game in Play (1 = normal)", 0, 10);
    r.on_change("game.time_scale", [this](const cvar::Var& v) { set_play_time_scale(v.get_float()); });
    (void)r.add_int("game.view_size", static_cast<std::int64_t>(game_view_size_), "Game view size in Play (index, 0 = free)", 0,
                    static_cast<std::int64_t>(std::size(kGameViewSizes)) - 1);
    r.on_change("game.view_size", [this](const cvar::Var& v) { set_game_view_size(static_cast<std::size_t>(v.get_int())); });
    (void)r.add_bool("game.playing", false, "Whether Play is running (read-only; use play and stop)", cvar::ReadOnly);

    const auto add = [&](const char* name, const char* help, cvar::Command fn) { (void)r.add_command(name, help, std::move(fn)); };
    add("play", "Start Play (or resume from pause)", [this](std::span<const std::string>) {
        if (!project_) return Result<std::string>(make_error(ErrorCode::Unsupported, "open a project first"));
        play();
        return ok_text("playing");
    });
    add("pause", "Pause Play", [this](std::span<const std::string>) {
        pause();
        return ok_text(play_state_ == PlayState::Paused ? "paused" : "not playing");
    });
    add("stop", "Stop Play and go back to editing", [this](std::span<const std::string>) {
        stop();
        return ok_text("stopped");
    });
    add("save", "Save the open scene", [this](std::span<const std::string>) -> Result<std::string> {
        if (!project_) return make_error(ErrorCode::Unsupported, "open a project first");
        if (auto st = save_scene(); !st.ok()) return st.error();
        return std::string("saved");
    });
    add("gpu_capture", "Capture the next N frames with RenderDoc (default 1); gpu_capture open shows the newest",
        [this](std::span<const std::string> a) -> Result<std::string> {
            if (!a.empty() && a[0] == "open") {
                if (auto st = open_gpu_capture(); !st) return st.error();
                return std::string("opening RenderDoc");
            }
            std::uint32_t frames = 1;
            if (!a.empty()) {
                // Whole-string parse: "-1", "3abc" and "4294967297" used to wrap or truncate (ADR-1408).
                const auto parsed = std::from_chars(a[0].data(), a[0].data() + a[0].size(), frames);
                if (parsed.ec != std::errc{} || parsed.ptr != a[0].data() + a[0].size() || frames < 1 || frames > 10)
                    return make_error(ErrorCode::InvalidArgument, "usage: gpu_capture [frames 1-10 | open]");
            }
            if (auto st = capture_gpu_frame(frames); !st) return st.error();
            return std::format("capturing {} frame{} into {}", frames, frames == 1 ? "" : "s", gpu_capture_dir().string());
        });
    add("stats", "Rendering numbers of the last frame", [this](std::span<const std::string>) -> Result<std::string> {
        if (!project_) return std::string("no project open");
        const auto& rs = render_stats();
        return std::format("{} draws, {:.1f}k triangles, {} submitted, {} x {} viewport, {} quality", rs.main_batches,
                           static_cast<double>(rs.triangles) / 1000.0, rs.submitted, viewport_w_, viewport_h_,
                           render::quality_tier_name(quality_));
    });
    add("clear", "Clear the Console", [this](std::span<const std::string>) {
        clear_console();
        return ok_text({});
    });
    add("select", "Select the first object whose name contains the text", [this](std::span<const std::string> args) -> Result<std::string> {
        if (!project_ || args.empty()) return make_error(ErrorCode::InvalidArgument, "usage: select <name>");
        std::string needle = args[0];
        for (std::size_t i = 1; i < args.size(); ++i) needle += " " + args[i];
        scene::Scene& s = active_scene();
        scene::Entity hit = scene::kNullEntity;
        s.world().each<scene::Name>([&](scene::Entity e, const scene::Name& n) {
            if (hit.is_null() && kit::contains_icase(n.value, needle)) hit = e;
        });
        if (hit.is_null()) return make_error(ErrorCode::NotFound, std::format("nothing named like '{}'", needle));
        select(hit, false);
        frame_selected();
        return std::format("selected {}", s.world().get<scene::Name>(hit)->value);
    });
}

void Editor::sync_console_vars() {
    cvar::Registry& r = cvars_;
    // Menus and shortcuts change the same settings; refresh the mirrors first (no-op callbacks).
    (void)r.set("r.quality", render::quality_tier_name(quality_), true);
    (void)r.set("editor.ui_scale", std::format("{}", ui_scale_), true);
    (void)r.set("editor.autosave_seconds", std::format("{}", autosave_seconds_), true);
    (void)r.set("editor.redraw", redraw_mode_name(redraw_mode_), true);
    (void)r.set("editor.experience", experience_name(experience_), true);
    (void)r.set("game.time_scale", std::format("{}", play_time_scale_), true);
    (void)r.set("game.view_size", std::to_string(game_view_size_), true);
    (void)r.set("game.playing", play_state_ != PlayState::Editing ? "true" : "false", true);
    if (play_cvars_) {
        (void)play_cvars_->set("r.quality", render::quality_tier_name(quality_), true);
        if (const cvar::Var* v = play_cvars_->find("game.time_scale"); v && v->get_float() != play_time_scale_)
            (void)play_cvars_->set("game.time_scale", std::format("{}", play_time_scale_), true);
    }
}

void Editor::make_play_cvars() {
    play_cvars_ = std::make_unique<cvar::Registry>();
    cvar::Registry& r = *play_cvars_;
    // What the player registers and games read (ADR-1003): the quality tier (read-only here;
    // Studio's own r.quality changes it) and the game speed, which drives Studio's Play speed.
    std::vector<std::string> tiers;
    for (const render::QualityTier t : {render::QualityTier::Low, render::QualityTier::Medium, render::QualityTier::High, render::QualityTier::Ultra})
        tiers.emplace_back(render::quality_tier_name(t));
    (void)r.add_string("r.quality", std::string(render::quality_tier_name(quality_)), "Rendering quality (change it with Studio's r.quality)",
                       tiers, cvar::ReadOnly);
    (void)r.add_float("game.time_scale", play_time_scale_, "Speed of the game in Play (1 = normal)", 0, 10);
    r.on_change("game.time_scale", [this](const cvar::Var& v) { set_play_time_scale(v.get_float()); });
}

Result<std::string> Editor::run_console_line(std::string_view line) {
    sync_console_vars();
    GAMUT_LOG_INFO("console", "> {}", line);
    // ADR-1564: a name only the playing game declared goes to the game's registry.
    cvar::Registry* target = &cvars_;
    if (play_cvars_) {
        const std::size_t b = line.find_first_not_of(' ');
        const std::string_view rest = b == std::string_view::npos ? std::string_view{} : line.substr(b);
        const std::string_view name = rest.substr(0, std::min(rest.find_first_of(" ;"), rest.size()));
        if (!name.empty() && !cvars_.find(name) && !cvars_.has_command(name) && (play_cvars_->find(name) || play_cvars_->has_command(name)))
            target = play_cvars_.get();
    }
    auto out = target->execute(line);
    if (!out) {
        GAMUT_LOG_WARN("console", "{}", out.error().message);
        return out;
    }
    for (std::size_t start = 0; start < out.value().size();) {
        const std::size_t end = std::min(out.value().find('\n', start), out.value().size());
        GAMUT_LOG_INFO("console", "{}", std::string_view(out.value()).substr(start, end - start));
        start = end + 1;
    }
    if (console_history_.empty() || console_history_.back() != line) console_history_.emplace_back(line);
    if (console_history_.size() > 100) console_history_.erase(console_history_.begin());
    return out;
}

void Editor::draw_console_command_line() {
    struct State {
        Editor* ed;
    };
    ImGui::Separator();
    kit::icon(kit::Icon::Step, tk::kTextMuted);
    ImGui::SameLine(0, tk::kSpace2);
    ImGui::SetNextItemWidth(-1);
    State st{this};
    const auto callback = [](ImGuiInputTextCallbackData* data) -> int {
        Editor* ed = static_cast<State*>(data->UserData)->ed;
        if (data->EventFlag == ImGuiInputTextFlags_CallbackCompletion) {
            const std::string_view text(data->Buf, static_cast<std::size_t>(data->BufTextLen));
            if (text.find(' ') != std::string_view::npos) return 0; // names only
            auto names = ed->cvars_.complete(text);
            if (ed->play_cvars_) { // ADR-1564: the playing game's names too
                for (auto& n : ed->play_cvars_->complete(text))
                    if (std::find(names.begin(), names.end(), n) == names.end()) names.push_back(std::move(n));
                std::sort(names.begin(), names.end());
            }
            if (names.empty()) return 0;
            std::string common = names.front();
            for (const auto& n : names) {
                std::size_t k = 0;
                while (k < common.size() && k < n.size() && common[k] == n[k]) ++k;
                common.resize(k);
            }
            if (names.size() == 1) common += ' ';
            data->DeleteChars(0, data->BufTextLen);
            data->InsertChars(0, common.c_str());
            if (names.size() > 1 && common.size() == text.size()) {
                std::string all;
                for (const auto& n : names) all += (all.empty() ? "" : "  ") + n;
                GAMUT_LOG_INFO("console", "{}", all);
            }
        } else if (data->EventFlag == ImGuiInputTextFlags_CallbackHistory) {
            auto& hist = ed->console_history_;
            if (hist.empty()) return 0;
            int& pos = ed->console_history_pos_;
            if (data->EventKey == ImGuiKey_UpArrow) pos = pos < 0 ? static_cast<int>(hist.size()) - 1 : std::max(0, pos - 1);
            else if (data->EventKey == ImGuiKey_DownArrow) pos = pos < 0 ? -1 : (pos + 1 >= static_cast<int>(hist.size()) ? -1 : pos + 1);
            data->DeleteChars(0, data->BufTextLen);
            if (pos >= 0) data->InsertChars(0, hist[static_cast<std::size_t>(pos)].c_str());
        }
        return 0;
    };
    const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCompletion |
                                      ImGuiInputTextFlags_CallbackHistory;
    bool entered = false;
    {
        const kit::MonoFont mono;
        entered = ImGui::InputTextWithHint("##console_line", "Command or variable (help, stats, r.quality high, Tab completes)",
                                           &console_line_, flags, callback, &st);
    }
    if (entered) {
        if (!console_line_.empty()) (void)run_console_line(console_line_);
        console_line_.clear();
        console_history_pos_ = -1;
        ImGui::SetKeyboardFocusHere(-1); // keep typing
    }
}

} // namespace gamut::editor
