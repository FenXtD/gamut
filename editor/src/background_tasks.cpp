// SPDX-License-Identifier: Apache-2.0
// Background Tasks (ADR-1147): one place in the status bar that lists everything Studio is doing
// in the background (imports, the project check, the lighting bake, exports, diagnostics bundles,
// tests, VCS pull and push), how long each has run, its progress where it
// is known, and Show / Cancel buttons. Built from each job's own state every frame.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/ui/style.hpp"

#include <imgui.h>

#include <chrono>
#include <cfloat>
#include <ctime>
#include <format>

namespace gamut::editor {

namespace tk = ui::tokens;

namespace {

double steady_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string elapsed(double s) {
    const auto t = static_cast<long long>(s);
    if (t < 60) return std::format("{}s", t);
    if (t < 3600) return std::format("{}m {:02}s", t / 60, t % 60);
    return std::format("{}h {:02}m", t / 3600, (t / 60) % 60);
}

std::string clock_time(std::chrono::system_clock::time_point t) {
    const std::time_t tt = std::chrono::system_clock::to_time_t(t);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    return std::format("{:02}:{:02}", tm.tm_hour, tm.tm_min);
}

} // namespace

const char* Editor::background_task_name(BackgroundTaskKind kind) noexcept {
    switch (kind) {
    case BackgroundTaskKind::Import: return "Importing assets";
    case BackgroundTaskKind::ProjectCheck: return "Checking the project";
    case BackgroundTaskKind::LightingBake: return "Baking lighting";
    case BackgroundTaskKind::Export: return "Exporting the game";
    case BackgroundTaskKind::DiagnosticsBundle: return "Creating a diagnostics bundle";
    case BackgroundTaskKind::Tests: return "Running tests";
    case BackgroundTaskKind::VcsPull: return "Pulling changes";
    case BackgroundTaskKind::VcsPush: return "Pushing commits";
    case BackgroundTaskKind::CharacterSave: return "Saving a character";
    case BackgroundTaskKind::Count: break;
    }
    return "Background task";
}

const char* Editor::background_task_outcome_name(BackgroundTaskOutcome o) noexcept {
    switch (o) {
    case BackgroundTaskOutcome::Done: return "Done";
    case BackgroundTaskOutcome::Failed: return "Failed";
    case BackgroundTaskOutcome::Cancelled: return "Cancelled";
    case BackgroundTaskOutcome::Unknown: break;
    }
    return "Finished";
}

void Editor::set_task_outcome(BackgroundTaskKind kind, BackgroundTaskOutcome outcome, std::string result) {
    if (kind >= BackgroundTaskKind::Count) return;
    task_outcome_[static_cast<std::size_t>(kind)] = {outcome, std::move(result)};
}

std::vector<Editor::BackgroundTask> Editor::background_tasks() {
    using K = BackgroundTaskKind;
    std::vector<BackgroundTask> out;
    const double now = steady_seconds();
    const auto note = [&](K kind, bool running, std::string detail = {}, float fraction = -1.0f, bool cancellable = false) {
        double& since = task_started_[static_cast<std::size_t>(kind)];
        std::string& last_detail = task_detail_[static_cast<std::size_t>(kind)];
        auto& outcome = task_outcome_[static_cast<std::size_t>(kind)];
        if (!running) {
            if (since > 0.0) { // it was running when last listed: keep it as finished (ADR-1202)
                finished_tasks_.push_front({kind, background_task_name(kind), std::move(last_detail), now - since,
                                            std::chrono::system_clock::now(), outcome.first, std::move(outcome.second)});
                outcome = {};
                if (finished_tasks_.size() > 8) finished_tasks_.pop_back();
                last_task_finish_ = now;
            }
            since = 0.0;
            last_detail.clear();
            return;
        }
        if (since <= 0.0) {
            since = now;
            outcome = {}; // an outcome left from a run too short to be listed is not this run's
        }
        last_detail = detail;
        out.push_back({kind, background_task_name(kind), std::move(detail), fraction, now - since, cancellable});
    };
    {
        std::string detail;
        float fraction = -1.0f;
        bool busy = false;
        if (imports_) {
            const assets::ImportProgress ip = imports_->progress();
            busy = ip.busy();
            if (!busy && task_started_[static_cast<std::size_t>(K::Import)] > 0.0) {
                // The queue's counts still describe the batch that just ended (ADR-1635).
                std::string r = std::format("{} imported", ip.imported);
                if (ip.up_to_date) r += std::format(", {} up to date", ip.up_to_date);
                if (ip.failed) r += std::format(", {} failed", ip.failed);
                if (ip.cancelled) r += std::format(", {} cancelled", ip.cancelled);
                const auto o = ip.failed ? BackgroundTaskOutcome::Failed
                               : ip.cancelled ? BackgroundTaskOutcome::Cancelled : BackgroundTaskOutcome::Done;
                set_task_outcome(K::Import, o, std::move(r));
            }
            if (busy) {
                fraction = ip.fraction();
                detail = std::format("{} of {}", ip.total - ip.queued - ip.running, ip.total);
                if (!ip.current.empty()) detail += ": " + ip.current.front();
                if (ip.failed) detail += std::format(" ({} failed)", ip.failed);
            }
        }
        note(K::Import, busy, std::move(detail), fraction, true);
    }
    note(K::ProjectCheck, checking_project(), "scenes, scripts and assets", -1.0f, true);
    note(K::LightingBake, baking_lighting(), bake_scene_, -1.0f, true);
    if (const player::ExportProgress* ep = export_progress())
        note(K::Export, true, std::format("{}: {} to {}", player::export_stage_label(ep->stage.load()), export_target_, export_output_),
             ep->fraction(), ep->cancellable() && !ep->cancel.load());
    else
        note(K::Export, exporting(), std::format("{} to {}", export_target_, export_output_));
    note(K::DiagnosticsBundle, creating_bundle(), bundle_output_);
    note(K::Tests, tests_running(), test_status_, -1.0f, true);
    note(K::VcsPull, vcs_pulling());
    note(K::VcsPush, vcs_pushing());
    note(K::CharacterSave, saving_character(), character_save_detail());
    return out;
}

void Editor::reap_abandoned_tasks() {
    const auto ready = [](auto& f) { return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready; };
    std::erase_if(abandoned_checks_, ready);
    std::erase_if(abandoned_bakes_, ready);
}

Status Editor::cancel_background_task(BackgroundTaskKind kind) {
    switch (kind) {
    case BackgroundTaskKind::Import:
        if (!imports_ || !imports_->progress().busy()) return make_error(ErrorCode::NotFound, "no import is running");
        (void)imports_->cancel_all();
        return {}; // the outcome comes from the queue's counts once it is idle
    case BackgroundTaskKind::Tests:
        if (!tests_running()) return make_error(ErrorCode::NotFound, "no test run is running");
        stop_tests();
        set_task_outcome(kind, BackgroundTaskOutcome::Cancelled, test_status_);
        return {};
    case BackgroundTaskKind::ProjectCheck:
        if (!check_future_.valid()) return make_error(ErrorCode::NotFound, "no project check is running");
        abandoned_checks_.push_back(std::move(check_future_)); // read-only: let it finish unseen
        check_future_ = {};
        check_again_ = false;
        notify("Project check cancelled; the Problems panel keeps the previous results");
        set_task_outcome(kind, BackgroundTaskOutcome::Cancelled, "the Problems panel keeps the previous results");
        return {};
    case BackgroundTaskKind::LightingBake:
        if (!bake_future_.valid()) return make_error(ErrorCode::NotFound, "lighting is not baking");
        abandoned_bakes_.push_back(std::move(bake_future_)); // its result is never written
        bake_future_ = {};
        notify("Bake Lighting cancelled; the scene keeps its previous lighting");
        set_task_outcome(kind, BackgroundTaskOutcome::Cancelled, "the scene keeps its previous lighting");
        return {};
    case BackgroundTaskKind::Export:
        if (!exporting()) return make_error(ErrorCode::NotFound, "no export is running");
        if (!cancel_export()) return make_error(ErrorCode::Unsupported, "the export is writing its files and cannot be stopped now");
        return {};
    default:
        return make_error(ErrorCode::Unsupported, std::format("{} cannot be cancelled", background_task_name(kind)));
    }
}

void Editor::show_background_task(BackgroundTaskKind kind) {
    switch (kind) {
    case BackgroundTaskKind::Import: show_panel(Panel::ImportQueue); break;
    case BackgroundTaskKind::ProjectCheck: show_panel(Panel::Problems); break;
    case BackgroundTaskKind::Export: show_export_ = true; break;
    case BackgroundTaskKind::DiagnosticsBundle: show_bundle_ = true; break;
    case BackgroundTaskKind::Tests: show_panel(Panel::TestRunner); break;
    case BackgroundTaskKind::VcsPull:
    case BackgroundTaskKind::VcsPush: show_panel(Panel::VersionControl); break;
    case BackgroundTaskKind::CharacterSave: show_panel(Panel::CharacterCreator); break;
    case BackgroundTaskKind::LightingBake: // progress and result go to the Console
    case BackgroundTaskKind::Count: focus_console(); break;
    }
}

void Editor::draw_background_tasks_button(const std::vector<BackgroundTask>& tasks) {
    // The latest finished task stays in the status bar for a few seconds (ADR-1202).
    const bool just_finished = !finished_tasks_.empty() && steady_seconds() - last_task_finish_ < 6.0;
    if (tasks.empty() && !just_finished) return;
    std::string label;
    if (tasks.empty()) {
        const FinishedBackgroundTask& f = finished_tasks_.front();
        label = std::format("{}: {}", background_task_outcome_name(f.outcome), f.label);
    } else if (tasks.size() == 1) {
        const BackgroundTask& t = tasks.front();
        label = t.kind == BackgroundTaskKind::Import && t.fraction >= 0.0f
                    ? std::format("Importing {}", t.detail.substr(0, t.detail.find(':')))
                    : std::format("{}...", t.label);
    } else {
        label = std::format("{} background tasks", tasks.size());
    }
    label += "##background_tasks";
    if (ImGui::SmallButton(label.c_str())) ImGui::OpenPopup("Background Tasks");
    kit::tooltip("What Studio is doing in the background - click for progress, Show and Cancel");

    ImGui::SetNextWindowSizeConstraints(ImVec2(ImGui::GetFontSize() * 24.0f, 0), ImVec2(ImGui::GetFontSize() * 40.0f, FLT_MAX));
    if (!ImGui::BeginPopup("Background Tasks")) return;
    ImGui::TextColored(tk::kTextMuted, "Background Tasks");
    ImGui::Separator();
    for (const BackgroundTask& t : tasks) {
        ImGui::PushID(static_cast<int>(t.kind));
        ImGui::TextUnformatted(t.label.c_str());
        ImGui::SameLine();
        ImGui::TextColored(tk::kTextMuted, "%s", elapsed(t.seconds).c_str());
        if (!t.detail.empty()) {
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 38.0f);
            ImGui::TextColored(tk::kTextMuted, "%s", t.detail.c_str());
            ImGui::PopTextWrapPos();
        }
        if (t.fraction >= 0.0f) ImGui::ProgressBar(t.fraction, ImVec2(-1.0f, 0.0f));
        if (ImGui::SmallButton("Show")) {
            show_background_task(t.kind);
            ImGui::CloseCurrentPopup();
        }
        if (t.cancellable) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Cancel"))
                if (auto st = cancel_background_task(t.kind); !st) notify(st.error().message, true);
        }
        ImGui::Spacing();
        ImGui::PopID();
    }
    if (tasks.empty()) ImGui::TextColored(tk::kTextMuted, "Nothing is running.");
    if (!finished_tasks_.empty()) {
        ImGui::Separator();
        ImGui::TextColored(tk::kTextMuted, "Recently finished");
        ImGui::SameLine();
        bool cleared = false;
        if (ImGui::SmallButton("Clear##finished")) cleared = true;
        kit::tooltip("Forget the finished tasks (their results stay in Notifications and the Console)");
        int id = 1000;
        for (const FinishedBackgroundTask& f : finished_tasks_) {
            ImGui::PushID(id++);
            const ImVec4 tone = f.outcome == BackgroundTaskOutcome::Failed      ? tk::kDanger
                                : f.outcome == BackgroundTaskOutcome::Cancelled ? tk::kWarning
                                : f.outcome == BackgroundTaskOutcome::Done      ? tk::kSuccess
                                                                                : tk::kTextMuted;
            ImGui::TextColored(tone, "%s", background_task_outcome_name(f.outcome));
            ImGui::SameLine();
            ImGui::TextUnformatted(f.label.c_str());
            ImGui::SameLine();
            ImGui::TextColored(tk::kTextMuted, "took %s, at %s", elapsed(f.seconds).c_str(), clock_time(f.at).c_str());
            if (!f.result.empty()) {
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 38.0f);
                ImGui::TextColored(f.outcome == BackgroundTaskOutcome::Failed ? tk::kDanger : tk::kText, "%s", f.result.c_str());
                ImGui::PopTextWrapPos();
            }
            if (!f.detail.empty()) {
                ImGui::PushTextWrapPos(ImGui::GetFontSize() * 38.0f);
                ImGui::TextColored(tk::kTextMuted, "%s", f.detail.c_str());
                ImGui::PopTextWrapPos();
            }
            if (ImGui::SmallButton("Show")) {
                show_background_task(f.kind);
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopID();
        }
        if (cleared) clear_finished_background_tasks();
    }
    ImGui::EndPopup();
}

} // namespace gamut::editor
