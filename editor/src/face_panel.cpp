// SPDX-License-Identifier: Apache-2.0
// Face panel (ADR-0569): a character's face in one place. Emotion buttons and mixes
// (animation::ExpressionComponent, ADR-0364), reactions, eye gaze and blinking (EyesComponent,
// ADR-0362) and typed lip-sync lines (LipSyncComponent, ADR-0349), previewed live while
// editing through the Animation preview, with what the face is doing now. Live face (ADR-1387)
// drives the face from a Live Link Face phone through the face performance layer (ADR-1165).
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include "gamut/audio/audio.hpp"
#include "gamut/core/fs.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <string>
#include <vector>

namespace gamut::editor {

namespace tk = ui::tokens;
using namespace scene;

constexpr const char* kAssetPayload = "GAMUT_ASSET"; // matches the asset browser's drag source

namespace {

bool has_face_part(const ecs::World& w, Entity e) {
    return w.get<animation::ExpressionComponent>(e) || w.get<animation::EyesComponent>(e) || w.get<animation::LipSyncComponent>(e);
}

std::string name_of(const Scene& s, Entity e) {
    const auto* n = s.world().get<Name>(e);
    return n ? n->value : std::string("Object");
}

std::string pretty(std::string_view v) {
    std::string out(v);
    if (!out.empty()) out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
    return out;
}

} // namespace

std::string face_emotion_mix(std::string_view a, std::string_view b, float mix) {
    const float m = std::isfinite(mix) ? std::clamp(mix, 0.0f, 1.0f) : 0.0f;
    if (b.empty() || m <= 0.0f || a == b) return std::string(a);
    if (m >= 1.0f) return std::string(b);
    return std::format("{} {:.2f}, {} {:.2f}", a, 1.0f - m, b, m);
}

Entity Editor::face_root(Entity e) {
    Scene& s = active_scene();
    auto& w = s.world();
    if (!w.alive(e)) return {};
    Entity animator{};
    for (Entity cur = e; !cur.is_null() && w.alive(cur); cur = s.parent(cur)) {
        if (has_face_part(w, cur)) return cur;
        if (animator.is_null() && w.get<animation::AnimatorComponent>(cur)) animator = cur;
    }
    return animator.is_null() ? e : animator;
}

Entity Editor::add_face(Entity e) {
    Scene& s = active_scene();
    const Entity root = face_root(e);
    if (root.is_null()) return {};
    auto& w = s.world();
    if (w.get<animation::ExpressionComponent>(root) && w.get<animation::EyesComponent>(root) && w.get<animation::LipSyncComponent>(root))
        return root;
    auto before = capture(s, {s.uuid(root)});
    if (!w.get<animation::ExpressionComponent>(root)) w.add<animation::ExpressionComponent>(root);
    if (!w.get<animation::EyesComponent>(root)) w.add<animation::EyesComponent>(root);
    if (!w.get<animation::LipSyncComponent>(root)) w.add<animation::LipSyncComponent>(root);
    record_edit("Bring Face to Life", std::move(before));
    return root;
}

bool Editor::set_face_emotion(Entity root, std::string emotion, float intensity) {
    Scene& s = active_scene();
    auto* x = s.world().alive(root) ? s.world().get<animation::ExpressionComponent>(root) : nullptr;
    if (!x) return false;
    if (play_state_ != PlayState::Editing) return animation::set_emotion(s, root, emotion, intensity);
    const float in = intensity >= 0.0f && std::isfinite(intensity) ? std::clamp(intensity, 0.0f, 2.0f) : x->intensity;
    if (x->emotion == emotion && x->intensity == in) return true;
    auto before = capture(s, {s.uuid(root)});
    x->emotion = emotion;
    x->intensity = in;
    record_edit(std::format("Emotion: {}", emotion), std::move(before));
    return true;
}

bool Editor::face_previewing() noexcept {
    if (!face_preview_) return false;
    const Entity t = animation_preview_target();
    return !t.is_null() && edit_scene().uuid(t) == face_preview_->root;
}

bool Editor::begin_face_preview(Entity root) {
    end_face_preview();
    if (play_state_ != PlayState::Editing) return false;
    Scene& s = edit_scene();
    if (!s.world().alive(root)) return false;
    FacePreview p;
    p.root = s.uuid(root);
    if (const auto* l = s.world().get<animation::LipSyncComponent>(root)) {
        p.lipsync = *l;
        p.had_lipsync = true;
    }
    p.had_performance = s.world().get<animation::FacePerformanceComponent>(root) != nullptr;
    if (!begin_animation_preview(root)) return false;
    face_preview_ = std::move(p);
    return true;
}

void Editor::end_face_preview() {
    if (!face_preview_) return;
    const FacePreview p = std::move(*face_preview_);
    face_preview_.reset();
    if (live_face_.connected && play_state_ == PlayState::Editing) disconnect_live_face();
    Scene& s = edit_scene();
    const Entity root = s.find(p.root);
    const Entity t = animation_preview_target();
    if (!t.is_null() && s.uuid(t) == p.root) end_animation_preview();
    if (root.is_null()) return;
    auto& w = s.world();
    // Lines said during the preview are not part of the scene.
    if (p.had_lipsync) {
        if (auto* l = w.get<animation::LipSyncComponent>(root)) *l = *p.lipsync;
    } else if (w.get<animation::LipSyncComponent>(root)) {
        w.remove<animation::LipSyncComponent>(root);
    }
    // A live face performance added by the preview goes too.
    if (!p.had_performance && w.get<animation::FacePerformanceComponent>(root)) w.remove<animation::FacePerformanceComponent>(root);
}

bool Editor::connect_live_face(Entity root, std::uint16_t port, bool smooth) {
    disconnect_live_face();
    Scene& s = active_scene();
    live_face_ = {};
    live_face_.smooth = smooth;
    if (!s.world().alive(root)) {
        live_face_.error = "No character selected";
        return false;
    }
    if (play_state_ == PlayState::Editing && !face_previewing() && !begin_face_preview(root)) {
        live_face_.error = "The live face needs an Animator on the character";
        return false;
    }
    std::string error;
    auto rx = anatomy::capture::LiveFaceReceiver::open({.port = port}, &error);
    if (!rx) {
        live_face_.error = error.empty() ? std::string("Could not open the UDP port") : error;
        return false;
    }
    live_face_rx_ = std::move(rx);
    if (smooth) live_face_smoother_.emplace();
    live_face_.connected = true;
    live_face_.root = s.uuid(root);
    live_face_.port = live_face_rx_->port();
    return true;
}

void Editor::disconnect_live_face() {
    live_face_rx_.reset();
    live_face_smoother_.reset();
    live_face_.connected = false;
}

std::size_t Editor::pump_live_face() {
    if (!live_face_.connected || !live_face_rx_) return 0;
    Scene& s = active_scene();
    const Entity root = s.find(live_face_.root);
    if (root.is_null() || !s.world().alive(root)) {
        disconnect_live_face();
        live_face_.error = "The character is gone";
        return 0;
    }
    if (play_state_ == PlayState::Editing && !face_previewing()) { // back from Play, or the preview was ended
        disconnect_live_face();
        live_face_.error = "Disconnected: the face preview ended";
        return 0;
    }
    std::vector<anatomy::capture::LiveFaceFrame> frames;
    live_face_rx_->poll(frames);
    live_face_.received = live_face_rx_->received();
    live_face_.rejected = live_face_rx_->rejected();
    if (live_face_.rejected > 0 && !live_face_rx_->last_error().empty()) live_face_.error = live_face_rx_->last_error();
    const anatomy::capture::LiveFaceFrame* newest = nullptr;
    for (anatomy::capture::LiveFaceFrame& f : frames) {
        if (!f.tracked) {
            ++live_face_.untracked;
            continue;
        }
        if (!live_face_.subject.empty() && f.subject != live_face_.subject) continue; // the first subject heard
        live_face_.subject = f.subject;
        if (live_face_smoother_) live_face_smoother_->apply(f);
        newest = &f;
    }
    if (!newest) return 0;
    const auto names = anatomy::expression_names();
    if (!animation::set_face_performance(s, root, names, newest->weights)) return 0;
    ++live_face_.applied;
    return 1;
}

bool Editor::face_react(Entity root, std::string_view reaction) {
    if (play_state_ == PlayState::Editing && !face_previewing()) return false;
    return animation::react(active_scene(), root, reaction);
}

bool Editor::face_say(Entity root, std::string_view line) {
    if (play_state_ == PlayState::Editing && !face_previewing()) return false;
    Scene& s = active_scene();
    if (!s.world().alive(root)) return false;
    return animation::speak(s, root, line);
}

std::vector<std::string> Editor::face_voice_clips() {
    std::vector<std::string> out;
    if (!db_) return out;
    for (const auto& r : db_->records())
        if (r.kind == assets::AssetKind::Audio) out.push_back(r.path);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

Status Editor::face_say_voice(Entity root, std::string_view line, const std::string& clip) {
    if (play_state_ == PlayState::Editing && !face_previewing())
        return Error{ErrorCode::InvalidArgument, "turn on Preview face (or Play) first"};
    Scene& s = active_scene();
    if (!s.world().alive(root)) return Error{ErrorCode::InvalidArgument, "no character"};
    if (clip.empty()) return Error{ErrorCode::InvalidArgument, "no voice clip chosen"};
    if (!project_) return Error{ErrorCode::InvalidArgument, "no project open"};
    std::shared_ptr<const animation::VoiceEnvelope> env;
    if (const auto it = face_voices_.find(clip); it != face_voices_.end()) {
        env = it->second;
    } else {
        auto file = fs::resolve_under(project_->assets_dir(), clip);
        if (!file) return Error{ErrorCode::InvalidArgument, std::format("voice clip '{}': {}", clip, file.error().message)};
        auto bytes = fs::read_binary(*file, 64ull << 20);
        if (!bytes) return Error{ErrorCode::InvalidArgument, std::format("voice clip '{}': {}", clip, bytes.error().message)};
        auto pcm = audio::decode_clip_mono(*bytes);
        if (!pcm) return Error{ErrorCode::InvalidArgument, std::format("voice clip '{}': {}", clip, pcm.error().message)};
        auto v = std::make_shared<animation::VoiceEnvelope>(animation::analyse_voice(pcm->samples, pcm->sample_rate));
        if (v->openness.empty()) return Error{ErrorCode::InvalidArgument, std::format("voice clip '{}' has no samples", clip)};
        env = std::move(v);
        face_voices_.emplace(clip, env);
    }
    if (!animation::speak(s, root, line, env.get())) return Error{ErrorCode::InvalidArgument, "the character cannot speak"};
    if (auto* a = audio::engine_of(s)) {
        audio::OneShot shot;
        shot.bus = audio::Bus::Voice;
        if (const auto* wt = s.world().get<WorldTransform>(root)) shot.position = wt->matrix[3].xyz();
        if (auto st = a->play_one_shot(clip, shot); !st) notify(std::format("Voice clip '{}': {}", clip, st.error().message), true);
    }
    return {};
}

void Editor::draw_face_panel() {
    // A preview ended elsewhere (Animation panel, Play, a deleted character) still restores.
    if (face_preview_ && !face_previewing()) end_face_preview();
    if (!show_face_) {
        if (face_preview_) end_face_preview();
        if (live_face_.connected) disconnect_live_face();
        return;
    }
    (void)pump_live_face();
    ImGui::SetNextWindowSize(ImVec2(400, 640), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::Face), &show_face_)) {
        ImGui::End();
        return;
    }
    Scene& s = active_scene();
    auto& w = s.world();
    const Entity sel = selected();
    if (sel.is_null() || !w.alive(sel)) {
        (void)kit::empty_state(kit::Icon::Search, "Select a character",
                               "Pick a character to set its emotion, make it react, choose what it looks at and make it speak a line.");
        ImGui::End();
        return;
    }
    const Entity root = face_root(sel);
    auto* x = w.get<animation::ExpressionComponent>(root);
    auto* eyes = w.get<animation::EyesComponent>(root);
    auto* lips = w.get<animation::LipSyncComponent>(root);
    const bool live = play_state_ != PlayState::Editing || face_previewing();
    ImGui::PushTextWrapPos(0);
    if (!x || !eyes || !lips) {
        ImGui::TextColored(tk::kTextMuted, "%s", (!x && !eyes && !lips)
                                                     ? std::format("{} has no face controls yet.", name_of(s, root)).c_str()
                                                     : std::format("{} is missing some face controls.", name_of(s, root)).c_str());
        ImGui::PopTextWrapPos();
        if (kit::icon_text_button("Bring Face to Life", kit::Icon::Plus, true, true, ImVec2(-1, 0))) (void)add_face(root);
        kit::tooltip("Adds Expression (emotions), Eyes (blinks and gaze) and LipSync (speech) to the character in one undo step");
        if (!x && !eyes && !lips) {
            ImGui::End();
            return;
        }
        ImGui::PushTextWrapPos(0);
    }
    ImGui::TextColored(tk::kInfo, "Face of \"%s\"", name_of(s, root).c_str());
    ImGui::PopTextWrapPos();

    // Live preview while editing.
    if (play_state_ == PlayState::Editing) {
        const bool can = w.get<animation::AnimatorComponent>(root) != nullptr;
        bool prev = face_previewing();
        ImGui::BeginDisabled(!can);
        if (kit::toggle("Preview face", &prev)) {
            if (prev) (void)begin_face_preview(root);
            else end_face_preview();
        }
        ImGui::EndDisabled();
        if (!can) kit::tooltip("Needs an Animator on the character (MIMIC and starter characters have one)");
        else kit::tooltip("Runs the face live while editing: emotions, blinks, glances and lines. Nothing it does is saved.");
    }

    // Emotion.
    if (x) {
        kit::section_label("Emotion");
        const auto mix = animation::parse_emotion(x->emotion);
        const std::string main = mix.empty() ? std::string("neutral") : mix.front().name;
        const auto& names = animation::emotion_names();
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (i % 4 != 0) ImGui::SameLine(static_cast<float>(i % 4) * 92.0f + ImGui::GetStyle().WindowPadding.x);
            const bool on = names[i] == main;
            if (on) ImGui::PushStyleColor(ImGuiCol_Button, tk::kAccent);
            if (ImGui::Button(pretty(names[i]).c_str(), ImVec2(88, 0)))
                (void)set_face_emotion(root, face_emotion_mix(names[i], face_mix_with_, face_mix_));
            if (on) ImGui::PopStyleColor();
        }
        kit::begin_props();
        if (ImGui::BeginCombo(kit::prop("Mix with"), face_mix_with_.empty() ? "Nothing" : pretty(face_mix_with_).c_str())) {
            if (ImGui::Selectable("Nothing", face_mix_with_.empty())) {
                face_mix_with_.clear();
                (void)set_face_emotion(root, main);
            }
            for (const std::string_view n : names)
                if (n != main && ImGui::Selectable(pretty(n).c_str(), face_mix_with_ == n)) {
                    face_mix_with_ = std::string(n);
                    if (face_mix_ <= 0.0f) face_mix_ = 0.3f;
                    (void)set_face_emotion(root, face_emotion_mix(main, face_mix_with_, face_mix_));
                }
            ImGui::EndCombo();
        }
        if (!face_mix_with_.empty()) {
            if (ImGui::SliderFloat(kit::prop("Mix amount"), &face_mix_, 0.0f, 1.0f, "%.2f") && play_state_ != PlayState::Editing)
                (void)set_face_emotion(root, face_emotion_mix(main, face_mix_with_, face_mix_));
            if (ImGui::IsItemDeactivatedAfterEdit()) (void)set_face_emotion(root, face_emotion_mix(main, face_mix_with_, face_mix_));
        }
        animation::ExpressionComponent c = *x;
        const auto track = [&](bool changed, const char* label) {
            if (ImGui::IsItemActivated() && face_drag_before_.empty()) face_drag_before_ = capture(s, {s.uuid(root)});
            if (changed) *x = c;
            if (ImGui::IsItemDeactivatedAfterEdit() && !face_drag_before_.empty()) {
                record_edit(label, std::move(face_drag_before_));
                face_drag_before_.clear();
            } else if (ImGui::IsItemDeactivated()) {
                face_drag_before_.clear();
            }
        };
        track(ImGui::SliderFloat(kit::prop("Intensity"), &c.intensity, 0.0f, 2.0f, "%.2f"), "Emotion Intensity");
        track(ImGui::SliderFloat(kit::prop("Change time"), &c.blend_time, 0.0f, 2.0f, "%.2f s"), "Emotion Change Time");
        track(ImGui::SliderFloat(kit::prop("Asymmetry"), &c.asymmetry, 0.0f, 1.0f, "%.2f"), "Face Asymmetry");
        kit::end_props();
        bool idle = c.idle_motion;
        if (ImGui::Checkbox("Breathing and micro expressions", &idle)) {
            auto before = capture(s, {s.uuid(root)});
            x->idle_motion = idle;
            record_edit(idle ? "Idle Face Motion On" : "Idle Face Motion Off", std::move(before));
        }
        ImGui::TextDisabled("Text: %s", x->emotion.c_str());

        kit::section_label("Reactions");
        ImGui::BeginDisabled(!live);
        const auto& reactions = animation::reaction_names();
        for (std::size_t i = 0; i < reactions.size(); ++i) {
            if (i % 5 != 0) ImGui::SameLine();
            if (ImGui::SmallButton(pretty(reactions[i]).c_str())) (void)face_react(root, reactions[i]);
        }
        ImGui::EndDisabled();
        if (!live) ImGui::TextDisabled("Turn on Preview face (or Play) to try reactions.");
    }

    // Eyes.
    if (eyes) {
        kit::section_label("Eyes");
        animation::EyesComponent c = *eyes;
        const Entity target = c.target.is_nil() ? Entity{} : s.find(c.target);
        const std::string current = target.is_null() ? std::string("Nobody (natural glances)") : name_of(s, target);
        kit::begin_props();
        if (ImGui::BeginCombo(kit::prop("Look at"), current.c_str())) {
            const auto set_target = [&](Uuid id, const char* label) {
                auto before = capture(s, {s.uuid(root)});
                eyes->target = id;
                record_edit(label, std::move(before));
                if (live) (void)animation::look_at(s, root, id);
            };
            if (ImGui::Selectable("Nobody (natural glances)", target.is_null())) set_target(Uuid{}, "Look at Nobody");
            int shown = 0;
            w.each<Name>([&](Entity e, const Name& n) {
                if (e == root || shown >= 64) return;
                const bool interesting = w.get<animation::AnimatorComponent>(e) || w.get<CameraComponent>(e) || s.parent(e).is_null();
                if (!interesting) return;
                ++shown;
                ImGui::PushID(static_cast<int>(e.index));
                if (ImGui::Selectable(n.value.c_str(), e == target)) set_target(s.uuid(e), "Look at Target");
                ImGui::PopID();
            });
            ImGui::EndCombo();
        }
        const auto track = [&](bool changed, const char* label) {
            if (ImGui::IsItemActivated() && face_drag_before_.empty()) face_drag_before_ = capture(s, {s.uuid(root)});
            if (changed) *eyes = c;
            if (ImGui::IsItemDeactivatedAfterEdit() && !face_drag_before_.empty()) {
                record_edit(label, std::move(face_drag_before_));
                face_drag_before_.clear();
            } else if (ImGui::IsItemDeactivated()) {
                face_drag_before_.clear();
            }
        };
        track(ImGui::InputText(kit::prop("Or nearest with tag"), &c.attend_tag), "Eyes Attend Tag");
        track(ImGui::SliderFloat(kit::prop("Blinks per minute"), &c.blink_rate, 0.0f, 60.0f, "%.0f"), "Blink Rate");
        track(ImGui::SliderFloat(kit::prop("Glance range"), &c.wander, 0.0f, 40.0f, "%.0f deg"), "Eyes Glance Range");
        track(ImGui::SliderFloat(kit::prop("Head follows"), &c.head_follow, 0.0f, 1.0f, "%.2f"), "Head Follow");
        track(ImGui::SliderFloat(kit::prop("Looks away"), &c.gaze_aversion, 0.0f, 1.0f, "%.2f"), "Gaze Aversion");
        kit::tooltip("Share of time the eyes leave the target while listening; people hold mutual gaze about 70-75%");
        kit::end_props();
        ImGui::BeginDisabled(!live);
        if (ImGui::SmallButton("Blink now")) (void)animation::blink_now(s, root);
        ImGui::EndDisabled();
    }

    // Live face (ADR-1387): a Live Link Face phone drives the face through FacePerformance.
    kit::section_label("Live face");
    if (live_face_.connected && live_face_.root == s.uuid(root)) {
        ImGui::Text("Listening on UDP port %u", unsigned(live_face_.port));
        ImGui::TextDisabled("%llu packets, %llu applied, %llu without a face, %llu bad%s%s",
                            static_cast<unsigned long long>(live_face_.received), static_cast<unsigned long long>(live_face_.applied),
                            static_cast<unsigned long long>(live_face_.untracked), static_cast<unsigned long long>(live_face_.rejected),
                            live_face_.subject.empty() ? "" : ", from ", live_face_.subject.c_str());
        if (const auto st = animation::face_performance_status(s, root); st.active)
            ImGui::Text("Driving %u blend shapes on %u meshes", st.targets, st.meshes);
        else if (live_face_.received == 0)
            ImGui::TextColored(tk::kTextMuted, "Waiting for the phone. In Live Link Face, add this computer's address and port %u.",
                               unsigned(live_face_.port));
        if (kit::icon_text_button("Disconnect", kit::Icon::Stop)) disconnect_live_face();
    } else {
        kit::begin_props();
        ImGui::InputInt(kit::prop("UDP port"), &live_face_port_, 0, 0);
        live_face_port_ = std::clamp(live_face_port_, 0, 65535);
        kit::end_props();
        ImGui::Checkbox("Smooth the stream", &live_face_.smooth);
        kit::tooltip("One Euro filtering of every channel (ADR-1163): steadier, with a little lag on fast motion");
        if (kit::icon_text_button("Connect Live Link Face", kit::Icon::Play, true))
            (void)connect_live_face(root, static_cast<std::uint16_t>(live_face_port_), live_face_.smooth);
        kit::tooltip("Listens for an iPhone running Live Link Face and plays its face on this character (unauthenticated UDP; "
                     "use it on a trusted network). While editing it runs through the face preview, so nothing is saved.");
        if (!live_face_.error.empty()) {
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(tk::kWarning, "%s", live_face_.error.c_str());
            ImGui::PopTextWrapPos();
        }
    }

    // Speech.
    if (lips) {
        kit::section_label("Speech");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##face_line", "Type a line to say", &face_line_);
        // Voice clip (ADR-1625): the mouth follows the recording's loudness and the clip plays.
        const std::vector<std::string> clips = face_voice_clips();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##face_voice", face_voice_clip_.empty() ? "No voice clip (typed line only)" : face_voice_clip_.c_str())) {
            if (ImGui::Selectable("No voice clip (typed line only)", face_voice_clip_.empty())) face_voice_clip_.clear();
            for (const auto& c : clips)
                if (ImGui::Selectable(c.c_str(), c == face_voice_clip_)) face_voice_clip_ = c;
            if (clips.empty()) ImGui::TextDisabled("No audio in this project yet: import a .wav, .ogg, .flac or .mp3");
            ImGui::EndCombo();
        }
        if (ImGui::BeginDragDropTarget()) {
            if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload(kAssetPayload)) {
                Uuid id;
                std::memcpy(&id, pl->Data, sizeof(Uuid));
                if (const auto* rec = db_ ? db_->find(id) : nullptr; rec && rec->kind == assets::AssetKind::Audio) face_voice_clip_ = rec->path;
            }
            ImGui::EndDragDropTarget();
        }
        kit::tooltip("A recording of the line: the mouth follows its loudness and the clip plays (drop an audio asset here)");
        const bool with_voice = !face_voice_clip_.empty();
        ImGui::BeginDisabled(!live || (face_line_.empty() && !with_voice));
        if (kit::icon_text_button("Say it", kit::Icon::Play, true)) {
            if (with_voice) {
                if (auto st = face_say_voice(root, face_line_, face_voice_clip_); !st) notify(st.error().message, true);
            } else {
                (void)face_say(root, face_line_);
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!live);
        if (kit::icon_text_button("Stop", kit::Icon::Stop)) animation::stop_speaking(s, root);
        ImGui::EndDisabled();
        if (!live)
            ImGui::TextDisabled("Turn on Preview face (or Play) to see the mouth move. Scripts: entity:speak(\"...\", {voice = \"%s\"})",
                                with_voice ? face_voice_clip_.c_str() : "audio/line.ogg");
    }

    // What the face is doing now.
    if (live) {
        kit::section_label("Now");
        const auto xs = animation::expression_status(s, root);
        const auto es = animation::eyes_status(s, root);
        const auto ls = animation::lipsync_status(s, root);
        if (xs.active)
            ImGui::Text("Feeling %s (%.0f%%)%s%s", xs.dominant.c_str(), xs.settle * 100.0f, xs.reaction.empty() ? "" : ", reacting: ",
                        xs.reaction.c_str());
        if (es.active)
            ImGui::Text("Eyes %s, %u blinks, %u glances%s", es.blink > 0.5f ? "closed" : "open", es.blinks, es.saccades,
                        es.averted ? ", looking away" : "");
        if (ls.valid && ls.playing) ImGui::Text("Speaking %.1f / %.1f s: %s", ls.time, ls.duration, ls.phonemes.c_str());
        // Blend shapes (ADR-1637): what each face shape is at this frame, strongest first.
        const auto shapes = face_blend_shapes(root);
        if (!shapes.empty()) {
            ImGuiStorage* st = ImGui::GetStateStorage();
            const ImGuiID all_id = ImGui::GetID("##face_shapes_all");
            bool all = st->GetBool(all_id, false);
            if (ImGui::CollapsingHeader(std::format("Blend shapes ({})###face_shapes", shapes.size()).c_str())) {
                if (ImGui::Checkbox("Show resting shapes", &all)) st->SetBool(all_id, all);
                kit::tooltip("Also list shapes at zero this frame");
                std::vector<const FaceBlendShape*> rows;
                for (const auto& b : shapes)
                    if (all || std::abs(b.weight) > 0.005f) rows.push_back(&b);
                std::stable_sort(rows.begin(), rows.end(), [](const FaceBlendShape* a, const FaceBlendShape* b) {
                    return std::abs(a->weight) > std::abs(b->weight);
                });
                if (rows.empty()) ImGui::TextDisabled("Every shape is at rest.");
                bool many_meshes = false;
                for (const auto& b : shapes) many_meshes = many_meshes || b.mesh != shapes.front().mesh;
                const float bar = std::max(60.0f, ImGui::GetContentRegionAvail().x * 0.4f);
                for (const auto* b : rows) {
                    ImGui::ProgressBar(std::clamp(b->weight, 0.0f, 1.0f), ImVec2(bar, 0), std::format("{:.2f}", b->weight).c_str());
                    ImGui::SameLine();
                    if (many_meshes) ImGui::Text("%s  (%s)", b->shape.c_str(), b->mesh.c_str());
                    else ImGui::TextUnformatted(b->shape.c_str());
                }
            }
        }
        const std::uint32_t meshes = std::max(xs.meshes, ls.meshes);
        if (meshes == 0) {
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(tk::kWarning, "No face blend shapes found under this character, so only the head and eyes can move. "
                                             "MIMIC and starter characters have ARKit face shapes.");
            ImGui::PopTextWrapPos();
        }
    }
    ImGui::End();
}

std::vector<Editor::FaceBlendShape> Editor::face_blend_shapes(Entity root) {
    std::vector<FaceBlendShape> out;
    if (play_state_ == PlayState::Editing && !face_previewing()) return out;
    animation::AnimationSystem* sys = animation_inspected();
    Scene& s = active_scene();
    auto& w = s.world();
    if (!sys || root.is_null() || !w.alive(root)) return out;
    // A node entity with weights drives its primitive children, so a child is listed only when
    // no parent carries the weights.
    std::vector<Entity> stack{root};
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        const auto kids = s.children(e);
        for (auto it = kids.rbegin(); it != kids.rend(); ++it) stack.push_back(*it);
        const bool holds = w.get<animation::MorphWeightsComponent>(e) != nullptr;
        const Entity p = s.parent(e);
        const bool parent_holds = !p.is_null() && w.get<animation::MorphWeightsComponent>(p) != nullptr;
        if (!holds && (parent_holds || !w.get<MeshRendererComponent>(e))) continue;
        const auto names = sys->morph_targets(s, e);
        for (std::size_t i = 0; i < names.size(); ++i) {
            const float v = sys->morph_weight(s, e, i).value_or(0.0f);
            out.push_back({name_of(s, e), names[i].empty() ? std::format("#{}", i) : names[i], std::isfinite(v) ? v : 0.0f});
        }
    }
    return out;
}

} // namespace gamut::editor
