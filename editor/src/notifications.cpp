// SPDX-License-Identifier: Apache-2.0
// Notification history (ADR-1148): notify() messages used to show in the status bar for four
// seconds and then disappear. The status bar now keeps the latest one (dimmed after those four
// seconds) as a button with the unread count, and its popup lists the last 200 with their time,
// errors in the danger colour, plus Copy and Clear.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/ui/style.hpp"

#include <imgui.h>

#include <algorithm>
#include <ctime>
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
            all += std::format("{} {}{}{}\n", clock_time(n.at), n.error ? "error: " : "", n.text,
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
        for (auto it = notifications_.rbegin(); it != notifications_.rend(); ++it) { // newest first
            ImGui::TextColored(tk::kTextMuted, "%s", clock_time(it->at).c_str());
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
