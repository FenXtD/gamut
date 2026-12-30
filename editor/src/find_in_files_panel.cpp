// SPDX-License-Identifier: Apache-2.0
// Find in Files panel (ADR-1144): searches every text file of the open project (scripts, scenes,
// prefabs, graphs, string tables, .meta files) with gamut::text_search, lists the matches by
// file, opens one at its line and replaces in all of them after a confirmation.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/ui/style.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <string>
#include <vector>

namespace gamut::editor {

namespace {

std::vector<std::string> split_filters(std::string_view text) {
    std::vector<std::string> out;
    std::string cur;
    for (const char c : text) {
        if (c == ',' || c == ';' || c == ' ') {
            if (!cur.empty()) out.push_back(std::move(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

text_search::Options options_from(const Editor::FindInFilesState& f) {
    text_search::Options o;
    o.query = f.query;
    o.match_case = f.match_case;
    o.whole_word = f.whole_word;
    o.regex = f.regex;
    o.include = split_filters(f.include);
    o.max_matches = 5000;
    return o;
}

} // namespace

void Editor::open_find_in_files(std::string_view query) {
    if (!query.empty()) find_.query = std::string(query);
    find_.focus_query = true;
    show_panel(Panel::FindInFiles);
}

Status Editor::run_find_in_files() {
    cancel_find_in_files();
    find_.error.clear();
    if (!project_) {
        find_.report.reset();
        find_.error = "Open a project to search its files.";
        return make_error(ErrorCode::InvalidArgument, "no project open");
    }
    auto report = text_search::find_in_files(project_->root(), options_from(find_));
    if (!report) {
        find_.report.reset();
        find_.error = report.error().message;
        return std::move(report).error();
    }
    find_.report = std::move(*report);
    return {};
}

Status Editor::start_find_in_files() {
    cancel_find_in_files();
    find_.error.clear();
    if (!project_) {
        find_.report.reset();
        find_.error = "Open a project to search its files.";
        return make_error(ErrorCode::InvalidArgument, "no project open");
    }
    find_started_ = std::chrono::steady_clock::now();
    // Its own cancel flag (ADR-1355): Cancel or a new search sets it and the walk stops at the
    // next file instead of reading the whole project unseen.
    find_cancel_ = std::make_shared<std::atomic<bool>>(false);
    find_future_ = std::async(std::launch::async, [root = project_->root(), opts = options_from(find_), cancel = find_cancel_] {
        return text_search::find_in_files(root, opts, cancel.get());
    });
    return {};
}

void Editor::cancel_find_in_files() {
    if (find_cancel_) find_cancel_->store(true, std::memory_order_relaxed);
    find_cancel_.reset();
    if (find_future_.valid()) abandoned_finds_.push_back(std::move(find_future_)); // stops at its next file
    find_future_ = {};
}

std::size_t Editor::wait_for_abandoned_finds() {
    std::size_t cancelled = 0;
    for (auto& f : abandoned_finds_) {
        const auto r = f.get();
        if (!r && r.error().code == ErrorCode::Cancelled) ++cancelled;
    }
    abandoned_finds_.clear();
    return cancelled;
}

void Editor::poll_find_in_files() {
    std::erase_if(abandoned_finds_, [](auto& f) { return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
    if (!find_future_.valid() || find_future_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    auto report = find_future_.get();
    find_future_ = {};
    find_cancel_.reset();
    if (!report) {
        find_.report.reset();
        find_.error = report.error().message;
        return;
    }
    find_.report = std::move(*report);
}

bool Editor::wait_for_find_in_files() {
    if (!find_future_.valid()) return false;
    find_future_.wait();
    poll_find_in_files();
    return true;
}

Result<text_search::ReplaceReport> Editor::replace_in_project(std::vector<std::string>* skipped) {
    if (!project_) return make_error(ErrorCode::InvalidArgument, "no project open");
    const text_search::Options opts = options_from(find_);
    auto found = text_search::find_in_files(project_->root(), opts);
    if (!found) return std::move(found).error();

    // The open scene lives in memory: never overwrite unsaved work, reopen it otherwise.
    std::string open_scene_rel;
    if (!scene_path_.empty())
        if (auto p = project_->resolve(scene_path_)) open_scene_rel = p->lexically_relative(project_->root()).generic_string();
    const bool scene_locked = dirty() || prefab_stage_.has_value();

    std::vector<std::string> files, held;
    for (const text_search::Match& m : found->matches) {
        if (!files.empty() && files.back() == m.file) continue;
        if (!held.empty() && held.back() == m.file) continue;
        bool keep = true;
        if (m.file == open_scene_rel && scene_locked) keep = false;
        // Script Editor tabs are keyed assets-relative under assets/, else project-relative.
        std::string key = m.file;
        if (key.starts_with("assets/")) key = key.substr(7);
        if (script_modified(key) || script_modified(m.file)) keep = false;
        (keep ? files : held).push_back(m.file);
    }
    if (skipped) *skipped = held;
    text_search::ReplaceReport report;
    if (!files.empty()) {
        auto r = text_search::replace_in_files(project_->root(), opts, find_.replacement, files);
        if (!r) return std::move(r).error();
        report = std::move(*r);
    }
    const bool scene_rewritten =
        !open_scene_rel.empty() && std::ranges::find(report.files, open_scene_rel) != report.files.end();
    if (scene_rewritten) {
        if (auto st = open_scene(scene_path_); !st) report.errors.push_back(open_scene_rel + ": cannot reopen: " + st.error().message);
    }
    poll_script_files(); // open tabs without edits follow the rewritten files
    (void)run_find_in_files();
    return report;
}

Status Editor::open_find_result(const text_search::Match& m) {
    if (script_editor_supports(m.file)) return open_script(m.file, static_cast<int>(m.line), static_cast<int>(m.character));
    if (db_) {
        std::string rel = m.file;
        if (rel.starts_with("assets/")) rel = rel.substr(7);
        if (rel.ends_with(".meta")) rel.resize(rel.size() - 5);
        if (const auto* rec = db_->find_path(rel)) {
            focus_asset(rec->uuid);
            show_panel(Panel::Assets);
            return {};
        }
    }
    return open_in_code_editor(m.file, static_cast<int>(m.line), static_cast<int>(m.character));
}

void Editor::draw_find_in_files() {
    if (!show_find_in_files_) return;
    if (!ImGui::Begin("Find in Files", &show_find_in_files_)) {
        ImGui::End();
        return;
    }
    if (!project_) {
        ImGui::TextDisabled("Open a project to search its files.");
        ImGui::End();
        return;
    }
    FindInFilesState& f = find_;
    bool search = false;
    if (f.focus_query) {
        ImGui::SetKeyboardFocusHere();
        f.focus_query = false;
    }
    ImGui::SetNextItemWidth(-200.0f);
    search |= ImGui::InputTextWithHint("##find_query", "Find", &f.query, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    search |= kit::icon_text_button("Search", kit::Icon::Search, false, !f.query.empty());
    ImGui::SameLine();
    search |= ImGui::Checkbox("Aa", &f.match_case);
    kit::tooltip("Match case");
    ImGui::SameLine();
    search |= ImGui::Checkbox("W", &f.whole_word);
    kit::tooltip("Whole word: the match starts and ends at a word boundary");
    ImGui::SameLine();
    search |= ImGui::Checkbox(".*", &f.regex);
    kit::tooltip("Regular expression (ECMAScript, one line at a time); $1 and $& work in the replacement");

    ImGui::SetNextItemWidth(-200.0f);
    ImGui::InputTextWithHint("##find_replace", "Replace with", &f.replacement);
    ImGui::SameLine();
    const bool have_matches = f.report && !f.report->matches.empty();
    if (kit::icon_text_button("Replace All", kit::Icon::Check, false, have_matches)) f.confirm_replace = true;
    kit::tooltip("Replace every match in every file listed below (asks first)");

    ImGui::SetNextItemWidth(-200.0f);
    search |= ImGui::InputTextWithHint("##find_include", "Files to include: *.luau, *.vscene", &f.include,
                                       ImGuiInputTextFlags_EnterReturnsTrue);
    kit::tooltip("Only these files (comma separated); empty searches every text file");

    if (search && !f.query.empty()) (void)start_find_in_files();
    poll_find_in_files();

    if (f.confirm_replace) {
        ImGui::OpenPopup("Replace in files?");
        f.confirm_replace = false;
    }
    if (ImGui::BeginPopupModal("Replace in files?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const std::size_t n = f.report ? f.report->matches.size() : 0;
        const std::size_t files = f.report ? f.report->files_matched : 0;
        ImGui::Text("Replace %zu match%s in %zu file%s with \"%s\"?", n, n == 1 ? "" : "es", files, files == 1 ? "" : "s",
                    f.replacement.c_str());
        ImGui::TextDisabled("Files are rewritten on disk; version control or the file's history can bring them back.");
        if (ImGui::Button("Replace All")) {
            std::vector<std::string> skipped;
            if (auto r = replace_in_project(&skipped); !r) {
                notify("Replace in files: " + r.error().message, true);
            } else {
                f.summary = std::format("Replaced {} match{} in {} file{}", r->replacements, r->replacements == 1 ? "" : "es",
                                        r->files.size(), r->files.size() == 1 ? "" : "s");
                if (!skipped.empty()) f.summary += std::format("; skipped {} with unsaved changes", skipped.size());
                if (r->lines_skipped > 0)
                    f.summary += std::format("; left {} line{} too complex for the regular expression unchanged", r->lines_skipped,
                                             r->lines_skipped == 1 ? "" : "s");
                notify(f.summary);
                for (const auto& e : r->errors) notify(e, true);
                for (const auto& s : skipped) notify(s + " has unsaved changes in Studio; save it and replace again", true);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    ImGui::Separator();
    if (find_in_files_running()) {
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - find_started_).count();
        ImGui::TextDisabled("Searching... %.1f s", secs);
        ImGui::SameLine();
        if (ImGui::SmallButton("Cancel##find")) cancel_find_in_files();
        kit::tooltip("Stop waiting for this search; the results shown are from the last one that finished");
    }
    if (!f.error.empty()) {
        ImGui::TextColored(ui::tokens::kDanger, "%s", f.error.c_str());
    } else if (f.report) {
        const text_search::Report& r = *f.report;
        ImGui::TextDisabled("%zu match%s in %zu of %zu files%s", r.matches.size(), r.matches.size() == 1 ? "" : "es", r.files_matched,
                            r.files_searched, r.truncated ? " (stopped at the limit; narrow the search)" : "");
        if (r.lines_skipped > 0) {
            ImGui::TextDisabled("%zu line%s too complex for the regular expression (it gave up)", r.lines_skipped,
                                r.lines_skipped == 1 ? "" : "s");
            kit::tooltip("The pattern backtracked too much on these lines (nested repeats such as (a*)*b); simplify it, or turn off "
                         "Regex to search them as plain text");
        }
        if (!f.summary.empty()) ImGui::TextDisabled("%s", f.summary.c_str());
    } else {
        ImGui::TextDisabled("Type text and press Enter to search every script, scene and text file of the project.");
    }

    if (f.report && ImGui::BeginChild("##find_results")) {
        const auto& ms = f.report->matches;
        std::size_t i = 0;
        while (i < ms.size()) {
            std::size_t j = i;
            while (j < ms.size() && ms[j].file == ms[i].file) ++j;
            const std::string head = std::format("{} ({})###f{}", ms[i].file, j - i, i);
            if (ImGui::TreeNodeEx(head.c_str(), ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth)) {
                for (std::size_t k = i; k < j; ++k) {
                    const text_search::Match& m = ms[k];
                    std::string shown = m.text;
                    std::ranges::replace(shown, '\t', ' ');
                    const std::size_t lead = shown.find_first_not_of(' ');
                    if (lead != std::string::npos && lead > 0) shown.erase(0, lead);
                    const std::string row = std::format("{:>5}: {}###m{}", m.line, shown, k);
                    if (ImGui::Selectable(row.c_str(), false, ImGuiSelectableFlags_AllowDoubleClick))
                        if (auto st = open_find_result(m); !st) notify(st.error().message, true);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s:%u:%u", m.file.c_str(), m.line, m.character);
                }
                ImGui::TreePop();
            }
            i = j;
        }
    }
    if (f.report) ImGui::EndChild();
    ImGui::End();
}

} // namespace gamut::editor
