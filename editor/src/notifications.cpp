// SPDX-License-Identifier: Apache-2.0
// Notification history (ADR-1148): notify() messages used to show in the status bar for four
// seconds and then disappear. The status bar now keeps the latest one (dimmed after those four
// seconds) as a button with the unread count, and its popup lists the last 200 with their time,
// errors in the danger colour, plus Copy and Clear. The history is saved per project (ADR-1522).
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/ui/style.hpp"

#include <imgui.h>

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <format>

namespace gamut::editor {

namespace tk = ui::tokens;

namespace {

std::string clock_time(std::chrono::system_clock::time_point t) {
    const std::time_t tt = std::chrono::system_clock::to_time_t(t);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    return std::format("{:02}:{:02}:{:02}", tm.tm_hour, tm.tm_min, tm.tm_sec);
}

// The date too, for rows from an earlier session.
std::string clock_date_time(std::chrono::system_clock::time_point t) {
    const std::time_t tt = std::chrono::system_clock::to_time_t(t);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

std::int64_t to_ms(std::chrono::system_clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
}
std::chrono::system_clock::time_point from_ms(std::int64_t ms) {
    return std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::milliseconds(ms)));
}

constexpr std::size_t kMaxHistory = 200;

// One line, at most `max` bytes (cut at a UTF-8 boundary), with an ellipsis when cut.
std::string one_line(std::string_view text, std::size_t max) {
    std::string out(text.substr(0, text.find('\n')));
    if (out.size() <= max && out.size() == text.size()) return out;
    if (out.size() > max) {
        std::size_t cut = max;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0u) == 0x80u) --cut;
        out.resize(cut);
    }
    return out + "...";
}

} // namespace

static fs::Path notification_history_file(const project::Project& p) { return p.root() / ".gamut" / "notifications.json"; }

void Editor::save_notification_history() {
    notifications_dirty_ = false;
    if (!project_) return;
    const fs::Path file = notification_history_file(*project_);
    std::error_code ec;
    if (notifications_.empty()) { // cleared: nothing to remember
        std::filesystem::remove(file, ec);
        return;
    }
    json::Value rows = json::Value::array();
    for (const Notification& n : notifications_) {
        json::Value o = json::Value::object();
        o.set("text", n.text);
        if (n.error) o.set("error", true);
        o.set("at", static_cast<double>(to_ms(n.at)));
        o.set("first_at", static_cast<double>(to_ms(n.first_at)));
        if (n.count > 1) o.set("count", static_cast<double>(n.count));
        if (!n.file.empty()) o.set("file", n.file);
        rows.push(std::move(o));
    }
    json::Value doc = json::Value::object();
    doc.set("format", "gamut.notifications");
    doc.set("version", 1);
    doc.set("rows", std::move(rows));
    std::filesystem::create_directories(file.parent_path(), ec);
    (void)fs::write_text_atomic(file, json::stringify(doc, true) + "\n");
}

void Editor::load_notification_history() {
    if (!project_) return;
    auto text = fs::read_text(notification_history_file(*project_), 4u << 20);
    if (!text) return;
    auto doc = json::parse(*text);
    if (!doc || !doc->is_object() || (*doc)["format"].as_string_or("") != "gamut.notifications") return;
    const json::Value& rows = (*doc)["rows"];
    if (!rows.is_array()) return;
    std::deque<Notification> earlier;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const json::Value& o = rows[i];
        if (!o.is_object() || !o["text"].is_string()) continue;
        Notification n;
        n.text = o["text"].as_string();
        n.error = o["error"].as_bool(false);
        n.at = from_ms(o["at"].as_int(0));
        n.first_at = o["first_at"].is_number() ? from_ms(o["first_at"].as_int(0)) : n.at;
        n.count = static_cast<std::uint32_t>(std::clamp<std::int64_t>(o["count"].as_int(1), 1, 1'000'000'000));
        n.file = o["file"].as_string_or("");
        n.earlier = true;
        if (!n.file.empty()) // the only button that does not need the session that made it
            n.actions.push_back({"Show in Folder", [this, f = n.file] {
                                     if (auto st = show_in_file_manager(f); !st.ok()) notify(st.error().message, true);
                                 }});
        earlier.push_back(std::move(n));
    }
    // This session's rows (from before the project opened) stay newest; a row repeated in both
    // keeps the newer one, merged with the older count.
    for (Notification& n : notifications_) {
        const auto same = std::find_if(earlier.begin(), earlier.end(), [&](const Notification& e) { return e.error == n.error && e.text == n.text; });
        if (same != earlier.end()) {
            n.count += same->count;
            n.first_at = std::min(n.first_at, same->first_at);
            if (n.actions.empty()) n.actions = std::move(same->actions);
            earlier.erase(same);
        }
    }
    for (auto it = earlier.rbegin(); it != earlier.rend(); ++it) notifications_.push_front(std::move(*it));
    while (notifications_.size() > kMaxHistory) notifications_.pop_front();
}

void Editor::draw_notifications_button() {
    if (notifications_.empty()) return;
    const Notification& last = notifications_.back();
    const bool fresh = status_time_ > 0.0;
    ImVec4 col = fresh ? tk::kText : tk::kTextMuted;
    if (last.error) col = fresh ? tk::kDanger : ui::with_alpha(tk::kDanger, 0.75f);
    std::string label = one_line(last.text, 72);
    if (last.count > 1) label += std::format(" x{}", last.count);
    if (unread_notifications_ > 1) label += std::format("  (+{})", unread_notifications_ - 1);
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    const bool open = ImGui::Selectable((label + "##notifications").c_str(), false, ImGuiSelectableFlags_None,
                                        ImVec2(ImGui::CalcTextSize(label.c_str()).x, 0));
    ImGui::PopStyleColor();
    kit::tooltip(unread_notification_errors_
                     ? "Notifications, with errors you have not seen - click for the history"
                     : "Latest notification - click for the history");
    if (fresh) { // ADR-1212, ADR-1446
        std::size_t pressed = last.actions.size();
        for (std::size_t b = 0; b < last.actions.size(); ++b) {
            ImGui::PushID(static_cast<int>(b));
            ImGui::SameLine();
            if (ImGui::SmallButton((last.actions[b].label + "##notification_action").c_str())) pressed = b;
            ImGui::PopID();
        }
        if (pressed < last.actions.size()) (void)run_notification_action(0, pressed); // after the loop: it may notify
    }
    if (open) {
        ImGui::OpenPopup("Notifications");
        mark_notifications_read();
    }

    ImGui::SetNextWindowSizeConstraints(ImVec2(ImGui::GetFontSize() * 26.0f, 0),
                                        ImVec2(ImGui::GetFontSize() * 48.0f, ImGui::GetFontSize() * 30.0f));
    if (!ImGui::BeginPopup("Notifications")) return;
    ImGui::TextColored(tk::kTextMuted, "Notifications (%zu)", notifications_.size());
    ImGui::SameLine();
    if (ImGui::SmallButton("Copy")) {
        std::string all;
        for (const Notification& n : notifications_)
            all += std::format("{} {}{}{}\n", n.earlier ? clock_date_time(n.at) : clock_time(n.at), n.error ? "error: " : "", n.text,
                               n.count > 1 ? std::format(" (x{})", n.count) : std::string());
        ImGui::SetClipboardText(all.c_str());
    }
    kit::tooltip("Copy every notification, with its time, to the clipboard");
    ImGui::SameLine();
    bool cleared = false;
    if (ImGui::SmallButton("Clear")) cleared = true;
    ImGui::Separator();
    if (ImGui::BeginChild("##list", ImVec2(0, std::min(ImGui::GetFontSize() * 24.0f,
                                                       ImGui::GetTextLineHeightWithSpacing() * (float(notifications_.size()) * 1.2f + 1.0f))))) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 46.0f);
        std::size_t run = notifications_.size(), run_button = 0; // run after the loop: an action may notify
        bool earlier_label = false;
        for (auto it = notifications_.rbegin(); it != notifications_.rend(); ++it) { // newest first
            if (it->earlier && !earlier_label) { // ADR-1522
                earlier_label = true;
                ImGui::Spacing();
                ImGui::TextColored(tk::kTextMuted, "Earlier sessions");
                ImGui::Separator();
            }
            ImGui::TextColored(tk::kTextMuted, "%s", (it->earlier ? clock_date_time(it->at) : clock_time(it->at)).c_str());
            ImGui::SameLine();
            if (it->count > 1) {
                ImGui::TextColored(tk::kTextMuted, "x%u", it->count);
                kit::tooltip(std::format("Repeated {} times since {} - the time is the latest one", it->count, clock_time(it->first_at)).c_str());
                ImGui::SameLine();
            }
            if (it->error) ImGui::TextColored(tk::kDanger, "%s", it->text.c_str());
            else ImGui::TextUnformatted(it->text.c_str());
            const auto row = static_cast<std::size_t>(it - notifications_.rbegin());
            for (std::size_t b = 0; b < it->actions.size(); ++b) {
                ImGui::PushID(static_cast<int>(row * kMaxNotificationActions + b));
                ImGui::SameLine();
                if (ImGui::SmallButton(it->actions[b].label.c_str())) run = row, run_button = b;
                ImGui::PopID();
            }
        }
        ImGui::PopTextWrapPos();
        if (run < notifications_.size()) (void)run_notification_action(run, run_button);
    }
    ImGui::EndChild();
    ImGui::EndPopup();
    if (cleared) clear_notifications();
}

} // namespace gamut::editor
