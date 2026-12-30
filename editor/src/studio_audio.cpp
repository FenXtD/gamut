// SPDX-License-Identifier: Apache-2.0
// Audio Mixer panel (ADR-0455): one channel strip per engine bus (volume, mute, low-pass, reverb
// send, sidechain ducking), the shared reverb, voice statistics and every sound source in the
// scene grouped by bus with preview. "Save to Project" keeps the mix in gamut.project, where the
// game applies it at start and on every scene change (ADR-0458); "Copy as Luau" turns it into
// script lines instead.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/audio/audio.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <string>

namespace gamut::editor {

using namespace scene;

namespace {

float to_db(float v) { return v <= 0.0001f ? -80.0f : 20.0f * std::log10(v); }

} // namespace

void Editor::draw_audio_mixer() {
    if (!show_audio_mixer_) return;
    ImGui::SetNextWindowSize(ImVec2(640, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::AudioMixer), &show_audio_mixer_)) {
        ImGui::End();
        return;
    }
    namespace tk = ui::tokens;
    audio::AudioEngine* a = audio();
    if (!a) {
        ImGui::TextColored(tk::kWarning, "Audio is not available (no output device, or it failed to start).");
        ImGui::End();
        return;
    }
    // Saved mix: compare the live mixer with gamut.project each frame (six buses, cheap).
    {
        const json::Value live = audio::mix_to_json(audio::capture_mix(*a));
        const json::Value saved = audio::mix_to_json(project_audio_mix());
        const bool playing = play_state_ != PlayState::Editing;
        const bool dirty = !(live == saved);
        ImGui::BeginDisabled(!dirty || playing || !project_);
        if (kit::icon_text_button("Save to Project", kit::Icon::Save)) {
            if (auto r = save_audio_mix_to_project(); !r.ok()) notify("audio mix: " + r.error().message, true);
            else notify("Audio mix saved to gamut.project");
        }
        kit::tooltip("The game starts with this mix and restores its effects on every scene change");
        ImGui::SameLine();
        if (ImGui::Button("Revert")) audio::apply_mix(*a, project_audio_mix());
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (playing) ImGui::TextDisabled("Stop Play to save");
        else if (dirty) ImGui::TextColored(tk::kWarning, "Unsaved changes");
        else ImGui::TextDisabled("Saved in project");
    }
    const audio::AudioStats st = a->stats();
    const audio::AcousticState ac = a->acoustics();
    kit::status_dot(st.device ? "Output device open" : "No output device", st.device ? tk::kSuccess : tk::kWarning);
    // Wrapped on its own line: next to the status dot it ran past a docked panel's edge.
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%u playing  |  %u mixed  |  %u waiting  |  %u one-shots", st.playing, st.real, st.virtual_voices, st.one_shots);
    // Mixer profile (ADR-1617): time per block and how much of the block's play time it uses.
    if (st.mix_blocks > 0) {
        ImGui::TextWrapped("Mix %.2f ms (mean %.2f, peak %.2f)  |  load %.0f%% (peak %.0f%%)", st.mix_ms_last, st.mix_ms_mean, st.mix_ms_peak,
                           st.mix_load * 100.0, st.mix_load_peak * 100.0);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Time the mixer spends on each audio block. Load is that time over the block's play time; near 100%% the sound breaks up. Click to reset the peaks.");
        if (ImGui::IsItemClicked()) a->reset_mix_profile();
    }
    ImGui::PopStyleColor();

    // Channel strips.
    // As many strips per row as fit (at least 78 px each), widened to fill the row, so a narrow
    // dock wraps to a second row instead of hiding buses past the right edge.
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const int per_row = std::clamp(static_cast<int>((avail + gap) / (78.0f + gap)), 1, static_cast<int>(audio::kBusCount));
    const float strip_w = std::min(132.0f, (avail - gap * static_cast<float>(per_row - 1)) / static_cast<float>(per_row));
    for (std::size_t i = 0; i < audio::kBusCount; ++i) {
        const auto bus = static_cast<audio::Bus>(i);
        std::string name(audio::bus_name(bus));
        if (bus == audio::Bus::Sfx) name = "SFX"; // engine names are Sfx and Ui (Luau accepts any case)
        if (bus == audio::Bus::Ui) name = "UI";
        if (i % static_cast<std::size_t>(per_row) != 0) ImGui::SameLine();
        ImGui::PushID(static_cast<int>(i));
        // Height follows the content: a fixed height scrolled, and the scrollbar ate the strip's width.
        ImGui::BeginChild("##strip", ImVec2(strip_w, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar);
        ImGui::TextUnformatted(name.c_str());
        float vol = a->bus_volume(bus);
        if (ImGui::VSliderFloat("##vol", ImVec2(28, 150), &vol, 0.0f, 2.0f, ""))
            a->set_bus_volume(bus, vol);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%.2f (%.1f dB)", vol, to_db(vol));
        ImGui::SameLine();
        // Ducking meter: how much this bus is turned down right now.
        {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float h = 150.0f, g = std::clamp(ac.duck[i], 0.0f, 1.0f);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(p, ImVec2(p.x + 8, p.y + h), ImGui::GetColorU32(tk::kSurfaceRaised), 2.0f);
            dl->AddRectFilled(ImVec2(p.x, p.y + h * (1.0f - g)), ImVec2(p.x + 8, p.y + h),
                              ImGui::GetColorU32(g < 0.99f ? tk::kWarning : tk::kSuccess), 2.0f);
            ImGui::Dummy(ImVec2(8, h));
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Ducking gain %.2f", g);
        }
        ImGui::Text("%.1f dB", to_db(vol));
        bool muted = a->bus_muted(bus);
        // A full-width toggle: a checkbox plus "Mute" did not fit a 78 px strip.
        if (muted) {
            ImGui::PushStyleColor(ImGuiCol_Button, tk::kWarning);
            ImGui::PushStyleColor(ImGuiCol_Text, tk::kSurfaceBase);
        }
        if (ImGui::Button(muted ? "Muted" : "Mute", ImVec2(-1, 0))) a->set_bus_muted(bus, !muted);
        if (muted) ImGui::PopStyleColor(2);
        if (bus != audio::Bus::Master) {
            float send = a->bus_reverb_send(bus);
            ImGui::SetNextItemWidth(-1);
            if (ImGui::SliderFloat("##send", &send, 0.0f, 1.0f, "Rev %.2f")) a->set_bus_reverb_send(bus, send);
            kit::tooltip("Reverb send: how much of this bus goes to the shared reverb");
            float lp = a->bus_lowpass(bus);
            ImGui::SetNextItemWidth(-1);
            if (ImGui::DragFloat("##lp", &lp, 50.0f, 0.0f, 22000.0f, lp <= 0 ? "LP off" : "LP %.0f")) a->set_bus_lowpass(bus, lp);
            kit::tooltip("Low-pass filter cutoff in Hz (0 = off). Muffles the bus, e.g. under water or in menus");
            audio::DuckSettings d = a->bus_ducking(bus);
            if (ImGui::SmallButton(d.enabled ? "Ducked..." : "Duck...")) ImGui::OpenPopup("##duck");
            if (ImGui::BeginPopup("##duck")) {
                ImGui::TextUnformatted(std::format("Turn {} down while another bus plays", name).c_str());
                bool changed = ImGui::Checkbox("Enabled", &d.enabled);
                if (ImGui::BeginCombo("Trigger", std::string(audio::bus_name(d.trigger)).c_str())) {
                    for (std::size_t t = 1; t < audio::kBusCount; ++t)
                        if (t != i && ImGui::Selectable(std::string(audio::bus_name(static_cast<audio::Bus>(t))).c_str(),
                                                        static_cast<std::size_t>(d.trigger) == t)) {
                            d.trigger = static_cast<audio::Bus>(t);
                            changed = true;
                        }
                    ImGui::EndCombo();
                }
                changed |= ImGui::SliderFloat("Depth", &d.depth, 0.0f, 1.0f);
                changed |= ImGui::SliderFloat("Attack (s)", &d.attack, 0.0f, 1.0f);
                changed |= ImGui::SliderFloat("Release (s)", &d.release, 0.0f, 3.0f);
                changed |= ImGui::SliderFloat("Look-ahead (s)", &d.lookahead, 0.0f, audio::kMaxDuckLookahead, "%.3f");
                ImGui::SetItemTooltip("Holds back sounds on the trigger bus so the ducking starts first (ADR-1234)");
                if (changed) a->set_bus_ducking(bus, d);
                ImGui::EndPopup();
            }
        }
        ImGui::EndChild();
        ImGui::PopID();
    }

    // Shared reverb.
    kit::section_label("Reverb");
    kit::begin_props();
    float decay = a->reverb_decay(), damping = a->reverb_damping();
    if (ImGui::SliderFloat(kit::prop("Decay"), &decay, 0.0f, 0.95f)) a->set_reverb_decay(decay);
    if (ImGui::SliderFloat(kit::prop("Damping"), &damping, 0.0f, 1.0f)) a->set_reverb_damping(damping);
    {
        // ADR-1297: an impulse response clip turns the shared reverb into a convolution reverb.
        static char ir[256] = {};
        if (!ImGui::IsAnyItemActive()) {
            const std::string cur = a->reverb_impulse();
            std::snprintf(ir, sizeof(ir), "%s", cur.c_str());
        }
        if (ImGui::InputText(kit::prop("Impulse"), ir, sizeof(ir), ImGuiInputTextFlags_EnterReturnsTrue))
            if (auto ir_st = a->set_reverb_impulse(ir); !ir_st) notify("reverb impulse: " + ir_st.error().message, true);
        ImGui::SetItemTooltip("Impulse response clip (.wav, .flac, ...): the reverb convolves with it instead of running "
                              "the algorithmic one. Empty = algorithmic. Decay and damping then do not apply.");
    }
    kit::end_props();
    if (!ac.zone.is_null()) {
        const Name* zn = active_scene().world().get<Name>(ac.zone);
        ImGui::TextDisabled("Listener is in reverb zone '%s' (weight %.2f)", zn ? zn->value.c_str() : "?", ac.zone_weight);
    }
    if (ac.underwater > 0.01f) ImGui::TextDisabled("Under water (%.0f%%)", ac.underwater * 100.0f);

    if (kit::icon_text_button("Copy as Luau", kit::Icon::Script)) {
        std::string code = "-- Mixer settings from Gamut Studio\n";
        for (std::size_t i = 0; i < audio::kBusCount; ++i) {
            const auto bus = static_cast<audio::Bus>(i);
            const std::string n(audio::bus_name(bus));
            code += std::format("audio.set_volume(\"{}\", {:.2f})\n", n, a->bus_volume(bus));
            if (a->bus_muted(bus)) code += std::format("audio.set_muted(\"{}\", true)\n", n);
            if (bus == audio::Bus::Master) continue;
            if (a->bus_lowpass(bus) > 0) code += std::format("audio.set_lowpass(\"{}\", {:.0f})\n", n, a->bus_lowpass(bus));
            if (a->bus_reverb_send(bus) > 0) code += std::format("audio.set_reverb_send(\"{}\", {:.2f})\n", n, a->bus_reverb_send(bus));
            if (const auto d = a->bus_ducking(bus); d.enabled)
                code += std::format("audio.set_ducking(\"{}\", \"{}\", {{ depth = {:.2f}, attack = {:.2f}, release = {:.2f}, lookahead = {:.3f} }})\n", n,
                                    audio::bus_name(d.trigger), d.depth, d.attack, d.release, d.lookahead);
        }
        ImGui::SetClipboardText(code.c_str());
        notify("Mixer settings copied as Luau; paste them into a script's start function");
    }
    kit::tooltip("Bus settings apply to this Studio session. Paste the copied lines into a script to use them in your game");

    // Sources by bus.
    kit::section_label("Sound sources in this scene");
    ecs::World& w = active_scene().world();
    int n_sources = 0;
    if (ImGui::BeginTable("##sources", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Object");
        ImGui::TableSetupColumn("Clip");
        ImGui::TableSetupColumn("Bus");
        ImGui::TableSetupColumn("Volume");
        ImGui::TableSetupColumn("Preview");
        ImGui::TableHeadersRow();
        w.each<audio::AudioSourceComponent>([&](Entity e, audio::AudioSourceComponent& src) {
            ImGui::PushID(n_sources++);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const Name* nm = w.get<Name>(e);
            if (ImGui::Selectable(nm ? nm->value.c_str() : "Unnamed", selected() == e, ImGuiSelectableFlags_SpanAllColumns |
                                                                                           ImGuiSelectableFlags_AllowOverlap))
                select(e);
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", src.clip.empty() ? "(none)" : src.clip.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(std::string(audio::bus_name(src.bus)).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%.2f%s", src.volume, src.loop ? "  loop" : "");
            ImGui::TableNextColumn();
            const bool playing = a->is_playing(e);
            if (ImGui::SmallButton(playing ? "Stop" : "Play")) {
                if (playing) a->stop(e);
                else if (auto r = a->play(active_scene(), e); !r.ok()) notify("Play: " + r.error().message, true);
            }
            ImGui::PopID();
        });
        ImGui::EndTable();
    }
    if (n_sources == 0) ImGui::TextDisabled("No sound sources. Add one from Place > Effects or the Inspector's Add Component.");
    ImGui::End();
}

} // namespace gamut::editor
