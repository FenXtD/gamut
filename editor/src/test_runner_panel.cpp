// SPDX-License-Identifier: Apache-2.0
// Test Runner panel (ADR-0850): runs the project's tests — Luau test cases in
// tests/**/*.test.luau and recorded sessions in tests/**/*.vcapture — through
// `gamut test <project> --json` in a child process and streams the results in. A failing case
// shows its message, its t:log lines and a link to the failing line in the code editor. The
// child process keeps a crashing or endless game away from Studio; Stop kills it.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/core/process.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cstdlib>
#include <format>
#include <fstream>
#include <string>
#include <vector>

namespace gamut::editor {

namespace tk = ui::tokens;
namespace sfs = std::filesystem;

namespace {

std::string test_cli() {
    if (const char* v = std::getenv("GAMUT_CLI"); v && *v) return v;
#if defined(_WIN32)
    const char* name = "gamut.exe";
#else
    const char* name = "gamut";
#endif
    const fs::Path next = fs::executable_dir() / name;
    std::error_code ec;
    return sfs::exists(next, ec) ? next.string() : std::string(name);
}

ImVec4 status_color(project::TestStatus s) {
    switch (s) {
    case project::TestStatus::Passed: return tk::kSuccess;
    case project::TestStatus::Skipped: return tk::kTextMuted;
    case project::TestStatus::Failed:
    case project::TestStatus::Error: return tk::kDanger;
    }
    return tk::kTextMuted;
}

const char* status_tag(project::TestStatus s) {
    switch (s) {
    case project::TestStatus::Passed: return "PASS";
    case project::TestStatus::Skipped: return "SKIP";
    case project::TestStatus::Failed: return "FAIL";
    case project::TestStatus::Error: return "ERROR";
    }
    return "";
}

constexpr std::string_view kTestTemplate = R"(-- Tests for this project (ADR-0850). Every function named test_<something> is a test case that
-- runs in a fresh copy of the game: press controls, wait frames and check what happened.
-- Run them in Studio (Window > Test Runner) or with `gamut test <project>`.
-- The full test API is in docs/SCRIPT_REFERENCE.md ("Testing your game").
local T = {}

-- T.scene = "scenes/level1.vscene" -- the scene each case starts in (default: the startup scene)
-- T.timeout = 600                  -- frames a case may run before it fails

function T:test_the_scene_loads(t)
    t:expect(#scene.query("Transform") > 0, "the startup scene has objects")
end

-- function T:test_player_moves_right(t)
--     local player = scene.find("Player")
--     local x = player.position.x
--     t:hold("D")
--     t:wait_seconds(0.5)
--     t:release("D")
--     t:expect(player.position.x > x, "D moves the player right")
-- end

return T
)";

} // namespace

Result<std::vector<std::string>> Editor::test_run_command(const TestRunRequest& r) const {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    std::vector<std::string> args{r.cli.empty() ? test_cli() : r.cli, "test", project_->root().string(), "--json"};
    if (!r.filter.empty()) args.insert(args.end(), {"--filter", r.filter});
    if (!r.files.empty()) {
        std::string list;
        for (const auto& f : r.files) {
            if (f.find(',') != std::string::npos)
                return make_error(ErrorCode::InvalidArgument, std::format("test file names cannot contain ',': {}", f));
            if (!list.empty()) list += ',';
            list += f;
        }
        args.insert(args.end(), {"--file", list});
    }
    if (r.stop_on_failure) args.emplace_back("--stop-on-failure");
    return args;
}

Status Editor::start_tests() { return start_tests(TestRunRequest{}); }

Status Editor::start_tests(const TestRunRequest& r) {
    if (test_process_) return make_error(ErrorCode::InvalidArgument, "the tests are already running");
    auto args = test_run_command(r);
    if (!args) return std::move(args).error();
    // Tests read the saved project: keep the open scene's edits in them.
    if (dirty() && !scene_path_.empty())
        if (Status st = save_scene(); !st) return st;
    process::LaunchOptions lo;
    lo.args = std::move(*args);
    lo.working_directory = project_->root().string();
    lo.stderr_to_stdout = true; // errors before the run starts arrive in order with the results
    lo.max_line_bytes = 4u * 1024u * 1024u;
    test_results_.clear();
    test_output_.clear();
    test_selected_ = static_cast<std::size_t>(-1);
    auto child = process::ChildProcess::spawn(lo);
    if (!child) {
        test_failed_ = true;
        test_status_ = std::format("Could not start {}: {}", lo.args[0], child.error().message);
        return make_error(child.error().code, test_status_);
    }
    test_process_ = std::move(child).value();
    test_failed_ = false;
    test_status_ = "Running tests...";
    return {};
}

void Editor::poll_tests() {
    if (!test_process_) return;
    const auto take = [&](const std::string& line) {
        if (line.empty()) return;
        if (line.front() == '{') {
            if (auto v = json::parse(line)) {
                if (auto res = project::test_result_from_json(*v)) {
                    record_test_result(std::move(*res));
                    return;
                }
            }
        }
        test_output_.push_back(line);
        if (test_output_.size() > 400) test_output_.erase(test_output_.begin());
    };
    for (int i = 0; i < 256; ++i) { // drain so the child never blocks on a full pipe
        auto line = test_process_->read_line(0);
        if (!line || !*line) break;
        take(**line);
    }
    const auto count = [&](project::TestStatus s) {
        return std::count_if(test_results_.begin(), test_results_.end(), [&](const auto& r) { return r.status == s; });
    };
    if (test_process_->running()) {
        test_status_ = std::format("Running... {} done, {} failed", test_results_.size(),
                                   count(project::TestStatus::Failed) + count(project::TestStatus::Error));
        return;
    }
    for (;;) {
        auto line = test_process_->read_line(0);
        if (!line) { // the last line without '\n' arrives as the error text
            const std::string& partial = line.error().message;
            if (const auto at = partial.find('{'); at != std::string::npos) take(partial.substr(at));
            break;
        }
        if (!*line) break;
        take(**line);
    }
    const std::optional<int> code = test_process_->exit_code();
    test_process_.reset();
    const auto passed = count(project::TestStatus::Passed), failed = count(project::TestStatus::Failed),
               skipped = count(project::TestStatus::Skipped), errors = count(project::TestStatus::Error);
    test_failed_ = failed + errors > 0 || !code || *code != 0;
    if (test_results_.empty() && code && *code == 0) {
        test_status_ = "No tests yet: add tests/<name>.test.luau (New Test File) or record a session into tests/.";
    } else if (test_results_.empty()) {
        test_status_ = test_output_.empty() ? std::format("gamut test exited with code {}", code ? *code : -1)
                                            : "gamut test failed: " + test_output_.back();
    } else {
        test_status_ = std::format("{} passed, {} failed, {} skipped, {} errors", passed, failed, skipped, errors);
        if (failed + errors == 0 && code && *code != 0)
            test_status_ += std::format(" (gamut test exited with code {})", *code);
    }
    notify(test_failed_ ? "Tests failed: " + test_status_ : "Tests passed: " + test_status_, test_failed_);
    set_task_outcome(BackgroundTaskKind::Tests, test_failed_ ? BackgroundTaskOutcome::Failed : BackgroundTaskOutcome::Done, test_status_);
}

bool Editor::tests_finished(int wait_ms) {
    if (!test_process_) return true;
    if (wait_ms > 0) (void)test_process_->wait(wait_ms);
    poll_tests();
    return !test_process_;
}

void Editor::stop_tests() {
    if (!test_process_) return;
    test_process_->kill();
    (void)test_process_->wait(2000);
    test_process_.reset();
    test_failed_ = true;
    test_status_ = std::format("Stopped after {} results", test_results_.size());
}

std::vector<project::TestFile> Editor::test_files() const {
    if (!project_) return {};
    return project::discover_tests(project_->root());
}

void Editor::record_test_result(project::TestCaseResult result) {
    std::erase_if(test_problems_, [&](const auto& p) { return p.file == result.file && p.name == result.name; });
    if (result.status == project::TestStatus::Failed || result.status == project::TestStatus::Error)
        test_problems_.push_back(result);
    test_results_.push_back(std::move(result));
}

Status Editor::open_test_result(const project::TestCaseResult& r) {
    if (!r.location.empty()) return open_script(r.location, r.line);
    if (r.file.ends_with(".vcapture")) return make_error(ErrorCode::InvalidArgument, "recorded sessions have no source line to open");
    return open_script(r.file);
}

Result<std::string> Editor::create_test_file(std::string_view name) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    std::string base;
    for (char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '_' || c == '-') base += c;
        else if (c == ' ' && !base.empty() && base.back() != '_') base += '_';
    }
    if (base.empty()) base = "gameplay";
    const fs::Path dir = project_->root() / "tests";
    std::error_code ec;
    sfs::create_directories(dir, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("could not create {}: {}", dir.string(), ec.message()));
    for (int n = 1; n < 1000; ++n) {
        const std::string file = n == 1 ? base + ".test.luau" : std::format("{}_{}.test.luau", base, n);
        auto written = fs::write_text_if_absent(dir / file, kTestTemplate);
        if (!written) return std::move(written).error();
        if (*written) return "tests/" + file;
    }
    return make_error(ErrorCode::InvalidArgument, "too many test files with that name");
}

void Editor::draw_test_runner() {
    poll_tests(); // also when the panel is closed: a run started from the palette keeps reporting
    if (!show_test_runner_) return;
    ImGui::SetNextWindowSize(ImVec2(520, 560), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::TestRunner), &show_test_runner_)) {
        ImGui::End();
        return;
    }
    if (!project_) {
        ImGui::TextColored(tk::kTextMuted, "Open a project to run its tests.");
        ImGui::End();
        return;
    }
    ImGui::PushTextWrapPos(0);
    const bool running = tests_running();
    if (running) {
        if (kit::icon_text_button("Stop", kit::Icon::Stop, false, true)) stop_tests();
    } else if (kit::icon_text_button("Run All", kit::Icon::Play, true, true)) {
        (void)start_tests(TestRunRequest{.stop_on_failure = test_stop_on_failure_});
    }
    ImGui::SameLine();
    bool any_failed = std::any_of(test_results_.begin(), test_results_.end(), [](const auto& r) {
        return r.status == project::TestStatus::Failed || r.status == project::TestStatus::Error;
    });
    if (kit::icon_text_button("Run Failed", kit::Icon::Undo, false, !running && any_failed)) {
        std::vector<std::string> files;
        for (const auto& r : test_results_)
            if ((r.status == project::TestStatus::Failed || r.status == project::TestStatus::Error) &&
                std::find(files.begin(), files.end(), r.file) == files.end())
                files.push_back(r.file);
        (void)start_tests(TestRunRequest{.filter = test_filter_, .files = files, .stop_on_failure = test_stop_on_failure_});
    }
    ImGui::SameLine();
    if (kit::icon_text_button("New Test File", kit::Icon::Plus, false, !running)) {
        if (auto f = create_test_file()) {
            notify("Created " + *f);
            (void)open_script(*f, 10);
        } else {
            notify(f.error().message, true);
        }
    }
    ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Stop at first failure").x - 48);
    ImGui::InputTextWithHint("##filter", "Filter: file or test name", &test_filter_);
    ImGui::SameLine();
    ImGui::Checkbox("Stop at first failure", &test_stop_on_failure_);
    if (!test_filter_.empty() && !running) {
        if (ImGui::SmallButton("Run Matching"))
            (void)start_tests(TestRunRequest{.filter = test_filter_, .stop_on_failure = test_stop_on_failure_});
    }
    if (!test_status_.empty())
        ImGui::TextColored(running ? tk::kTextMuted : test_failed_ ? tk::kDanger : tk::kSuccess, "%s", test_status_.c_str());
    ImGui::Separator();

    if (test_results_.empty() && !running) {
        const auto files = test_files();
        if (files.empty()) {
            ImGui::TextColored(tk::kTextMuted,
                               "No tests yet. A test file is a Luau script in tests/ whose test_<name> functions press "
                               "controls, wait and check the game (New Test File writes an example). Play sessions recorded "
                               "with `gamut run --record tests/<name>.vcapture` (or `gamut simulate --record`) replay as "
                               "tests and fail when the game no longer plays the same.");
        } else {
            ImGui::TextColored(tk::kTextMuted, "%zu test files:", files.size());
            for (const auto& f : files) {
                ImGui::PushID(f.path.c_str());
                if (ImGui::Selectable(f.path.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick) &&
                    ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && f.kind == project::TestFileKind::Script)
                    (void)open_script(f.path);
                if (ImGui::BeginPopupContextItem()) {
                    if (ImGui::MenuItem("Run This File")) (void)start_tests(TestRunRequest{.files = {f.path}});
                    if (f.kind == project::TestFileKind::Script && ImGui::MenuItem("Edit Script")) (void)open_script(f.path);
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
        }
    }

    const float detail_h = test_selected_ < test_results_.size() ? ImGui::GetTextLineHeightWithSpacing() * 7 : 0.0f;
    if (ImGui::BeginChild("##results", ImVec2(0, -detail_h), false)) {
        std::string last_file;
        for (std::size_t i = 0; i < test_results_.size(); ++i) {
            const auto& r = test_results_[i];
            if (r.file != last_file) {
                last_file = r.file;
                ImGui::TextDisabled("%s", r.file.c_str());
            }
            ImGui::PushID(static_cast<int>(i));
            ImGui::TextColored(status_color(r.status), "%-5s", status_tag(r.status));
            ImGui::SameLine();
            const std::string label = std::format("{}  ({} frames)", r.name, r.frames);
            if (ImGui::Selectable(label.c_str(), test_selected_ == i, ImGuiSelectableFlags_AllowDoubleClick)) {
                test_selected_ = i;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) (void)open_test_result(r);
            }
            if (ImGui::BeginPopupContextItem()) {
                if (ImGui::MenuItem("Run Again", nullptr, false, !running))
                    (void)start_tests(TestRunRequest{.filter = r.file + "::" + r.name});
                if (ImGui::MenuItem("Open Failing Line", nullptr, false, !r.location.empty())) (void)open_test_result(r);
                if (ImGui::MenuItem("Copy Message")) ImGui::SetClipboardText(r.message.c_str());
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }
        if (!test_output_.empty()) {
            ImGui::Separator();
            for (const auto& l : test_output_) ImGui::TextColored(tk::kTextMuted, "%s", l.c_str());
        }
    }
    ImGui::EndChild();
    if (test_selected_ < test_results_.size()) {
        const auto& r = test_results_[test_selected_];
        ImGui::Separator();
        if (!r.message.empty()) ImGui::TextColored(status_color(r.status), "%s", r.message.c_str());
        if (!r.location.empty()) {
            const std::string where = std::format("{}:{}", r.location, r.line);
            if (ImGui::SmallButton(where.c_str())) (void)open_test_result(r);
        }
        for (const auto& l : r.logs) ImGui::TextColored(tk::kTextMuted, "log: %s", l.c_str());
    }
    ImGui::PopTextWrapPos();
    ImGui::End();
}

} // namespace gamut::editor
