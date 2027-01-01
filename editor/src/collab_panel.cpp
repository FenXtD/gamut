// SPDX-License-Identifier: Apache-2.0
// Studio collaboration (ADR-2607): Share / Join, live edits through the undo stack, the
// Collaboration window (invite, people, activity) and the toolbar button.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cstdlib>
#include <format>
#include <unordered_map>

namespace gamut::editor {

using namespace scene;

namespace {

constexpr std::size_t kLogLines = 60;
// Others' edits wait while a drag or an inspector edit is in progress (applying them would fight
// the edit); at most this long, so a stuck gesture cannot stall the session.
constexpr double kMaxHold = 3.0;

std::string default_user_name() {
    for (const char* var : {"GAMUT_USER", "USER", "USERNAME", "LOGNAME"})
        if (const char* v = std::getenv(var); v && *v) {
            std::string n(v);
            if (!n.empty()) n[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(n[0])));
            return n.substr(0, 32);
        }
    return "Studio user";
}

ImVec4 rgb(std::uint32_t c) {
    return {static_cast<float>((c >> 16) & 255u) / 255.0f, static_cast<float>((c >> 8) & 255u) / 255.0f,
            static_cast<float>(c & 255u) / 255.0f, 1.0f};
}

void swatch(std::uint32_t colour) {
    const float h = ImGui::GetTextLineHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + h * 0.5f, p.y + h * 0.5f), h * 0.4f,
                                                ImGui::ColorConvertFloat4ToU32(rgb(colour)));
    ImGui::Dummy(ImVec2(h, h));
}

const char* permission_label(collab::Permission p) {
    switch (p) {
    case collab::Permission::Owner:
        return "Host";
    case collab::Permission::Editor:
        return "Can edit";
    case collab::Permission::Viewer:
        return "View only";
    }
    return "";
}

} // namespace

void Editor::set_collab_name(std::string name) {
    if (name.size() > 32) name.resize(32);
    collab_name_ = std::move(name);
}

void Editor::collab_note(std::string line) {
    collab_log_.push_back(std::move(line));
    if (collab_log_.size() > kLogLines) collab_log_.erase(collab_log_.begin());
}

Status Editor::collab_share() {
    if (collab_) return make_error(ErrorCode::InvalidArgument, "already in a session; leave it first");
    if (play_state_ != PlayState::Editing)
        return make_error(ErrorCode::InvalidArgument, "stop the game before sharing");
    if (prefab_stage_)
        return make_error(ErrorCode::InvalidArgument, "go back to the scene (prefab mode) before sharing");
    if (collab_name_.empty()) collab_name_ = default_user_name();
    collab::ShareOptions o;
    o.name = collab_name_;
    o.session_name = scene_path_.empty() ? std::string("Untitled scene") : scene_path_;
    auto s = collab::Session::share(*scene_, o);
    if (!s) return std::move(s).error();
    collab_ = std::move(s).value();
    collab_scene_ = scene_.get();
    collab_log_.clear();
    collab_view_only_told_ = false;
    undo_.set_observer([this](const std::string& l, const std::vector<EntityState>& f,
                              const std::vector<EntityState>& t) { collab_observe(l, f, t); });
    if (ImGui::GetCurrentContext()) ImGui::SetClipboardText(collab_->invite().c_str());
    collab_note("You started sharing " + o.session_name);
    notify("Sharing this scene. The invite is copied: send it to your teammates.");
    show_collab_ = true;
    return {};
}

Status Editor::collab_join(std::string_view invite, bool discard_unsaved) {
    if (play_state_ != PlayState::Editing)
        return make_error(ErrorCode::InvalidArgument, "stop the game before joining");
    if (prefab_stage_)
        return make_error(ErrorCode::InvalidArgument, "go back to the scene (prefab mode) before joining");
    if (auto parsed = collab::parse_invite(invite); !parsed) return std::move(parsed).error();
    if (dirty() && !discard_unsaved)
        return make_error(ErrorCode::InvalidArgument,
                          "this scene has unsaved changes; save it before joining (joining opens the shared scene)");
    if (collab_name_.empty()) collab_name_ = default_user_name();
    collab_leave();
    auto doc = std::make_unique<Scene>();
    auto s = collab::Session::join(*doc, invite, {.name = collab_name_});
    if (!s) return std::move(s).error();
    set_scene(std::move(doc), std::string()); // the document object stays where the session points
    collab_ = std::move(s).value();
    collab_scene_ = scene_.get();
    collab_log_.clear();
    collab_view_only_told_ = false;
    undo_.set_observer([this](const std::string& l, const std::vector<EntityState>& f,
                              const std::vector<EntityState>& t) { collab_observe(l, f, t); });
    collab_note("Joining...");
    show_collab_ = true;
    return {};
}

void Editor::collab_leave() {
    if (!collab_) return;
    const bool host = collab_->is_host();
    collab_->leave();
    collab_.reset();
    collab_scene_ = nullptr;
    undo_.set_observer({});
    collab_held_since_ = -1.0;
    collab_note(host ? "You stopped sharing" : "You left the session");
    notify(host ? "Stopped sharing: the others keep their copy of the scene"
                : "Left the session: the scene stays open here");
}

void Editor::collab_observe(const std::string& label, const std::vector<EntityState>& from,
                            const std::vector<EntityState>& to) {
    if (!collab_ || scene_.get() != collab_scene_ || play_state_ != PlayState::Editing) return;
    collab::Change change;
    change.label = label;
    std::unordered_map<Uuid, const EntityState*, UuidHash> before;
    for (const auto& e : from)
        before.emplace(e.uuid, &e);
    std::unordered_map<Uuid, bool, UuidHash> seen;
    for (const auto& e : to) {
        if (!seen.emplace(e.uuid, true).second) continue;
        const auto it = before.find(e.uuid);
        std::optional<json::Value> b = it == before.end() ? std::nullopt : it->second->snapshot;
        if (b == e.snapshot) continue;
        change.edits.push_back({e.uuid, std::move(b), e.snapshot});
    }
    if (change.edits.empty()) return;
    if (!collab_->can_edit()) {
        // View only: put the scene back the way the session has it.
        std::vector<EntityState> back;
        for (const auto& e : change.edits)
            back.push_back({e.uuid, e.before});
        (void)apply_states(*scene_, back);
        prune_selection();
        if (!collab_view_only_told_) notify("You can only watch in this session; ask the host to let you edit", true);
        collab_view_only_told_ = true;
        return;
    }
    (void)collab_->submit(std::move(change));
}

void Editor::update_collab() {
    if (!collab_) return;
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - collab_epoch_).count();
    // Hold others' edits during a gesture in progress: a gizmo drag, or an inspector field being
    // dragged or typed into (pending_dirty_; pending_before_ alone is refilled every frame an
    // entity is inspected, so it does not mean an edit is under way).
    const bool busy = gizmo_dragging() || pending_dirty_;
    if (busy) {
        if (collab_held_since_ < 0) collab_held_since_ = now;
        if (now - collab_held_since_ < kMaxHold) return;
    }
    collab_held_since_ = -1.0;

    collab::Presence p;
    p.scene = scene_path_;
    for (const Uuid& u : selection_) {
        if (p.selection.size() >= 256) break;
        p.selection.push_back(u);
    }
    p.has_camera = true;
    p.camera_position = camera_.target;
    p.activity = play_state_ != PlayState::Editing ? "Playing"
                 : prefab_stage_                   ? "Editing a prefab"
                 : gizmo_dragging()                ? "Moving"
                                                   : "";
    collab_->set_presence(p);
    collab_->update(now);

    bool touched = false, remote = false;
    const auto name_of = [&](collab::UserId id) {
        for (const auto& u : collab_->users())
            if (u.id == id) return u.id == collab_->me() ? std::string("You") : u.name;
        return std::string("Someone");
    };
    for (collab::Event& e : collab_->take_events()) {
        using T = collab::Event::Type;
        switch (e.type) {
        case T::Synced:
            touched = true;
            if (!collab_->is_host()) {
                // Use the host's scene path when this project has that scene, so Save writes it.
                const std::string& name = collab_->session_name();
                if (project_ && name.ends_with(".vscene"))
                    if (auto path = project_->resolve(name); path && std::filesystem::exists(*path)) scene_path_ = name;
                undo_.clear();
                undo_.mark_saved();
                update_title();
                if (collab_log_.size() <= 1) notify("Joined " + collab_->session_name() + ". Edits are shared live.");
                collab_note(e.message.empty() ? "Scene loaded from the host" : e.message);
            }
            break;
        case T::RemoteCommit:
            touched = remote = true;
            if (e.commit) collab_note(std::format("{}: {}", name_of(e.commit->author), e.commit->label));
            break;
        case T::Confirmed:
            break;
        case T::Conflict:
            if (e.conflict) {
                notify(e.conflict->message);
                collab_note("Conflict: " + e.conflict->message);
            }
            break;
        case T::UserJoined:
            if (e.user != collab_->me()) {
                notify(name_of(e.user) + " joined");
                collab_note(name_of(e.user) + " joined");
            }
            break;
        case T::UserLeft:
            collab_note((e.message.empty() ? name_of(e.user) : e.message) + " left");
            break;
        case T::UserChanged:
            for (const auto& u : collab_->users())
                if (u.id == e.user) {
                    collab_note(std::format("{} can now {}", name_of(u.id),
                                            u.permission == collab::Permission::Viewer ? "only watch" : "edit"));
                    if (u.id == collab_->me())
                        notify(u.permission == collab::Permission::Viewer ? "The host made you a viewer"
                                                                          : "You can edit now");
                }
            break;
        case T::Disconnected:
            collab_note("Connection lost: " + e.message);
            notify("Connection to the session lost; reconnecting...", true);
            break;
        case T::Reconnected:
            collab_note("Reconnected");
            notify("Reconnected to the session");
            break;
        case T::Closed:
            collab_note("Session ended: " + e.message);
            notify("The session ended" + (e.message.empty() ? std::string() : ": " + e.message) +
                       ". The scene stays open here.",
                   true);
            break;
        case T::Refused:
            collab_note(std::format("Refused an edit by {}: {}", name_of(e.user), e.message));
            break;
        }
    }
    if (touched) {
        prune_selection();
        if (remote) undo_.mark_unsaved(); // others changed the scene: it needs saving
        update_title();
    }
    if (collab_ && collab_->closed()) {
        collab_.reset();
        collab_scene_ = nullptr;
        undo_.set_observer({});
    }
}

void Editor::draw_collab_toolbar() {
    const bool editing = play_state_ == PlayState::Editing;
    if (kit::icon_text_button("Share##toolbar", kit::Icon::Globe, collab_ != nullptr,
                              project_.has_value() && (editing || collab_)))
        show_collab_ = true;
    kit::mark_anchor("toolbar.share");
    kit::tooltip(collab_ ? collab_->status().c_str() : "Share: work on this scene together with others, live");
    if (collab_) {
        ImGui::SameLine();
        const bool ok = collab_->live();
        kit::pill(collab_->status(), ok ? ui::Tone::Success : ui::Tone::Warning);
        if (ImGui::IsItemClicked()) show_collab_ = true;
    }
}

void Editor::draw_collaboration() {
    namespace tk = ui::tokens;
    if (!show_collab_) return;
    ImGui::SetNextWindowSize(ImVec2(520, 560), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Collaboration", &show_collab_)) {
        ImGui::End();
        return;
    }
    if (collab_name_.empty()) collab_name_ = default_user_name();
    const bool editing = play_state_ == PlayState::Editing;

    if (!collab_) {
        kit::heading("Work together, live");
        kit::subtitle("Everyone edits the same scene at once and sees each other's changes.");
        ImGui::Spacing();
        ImGui::SetNextItemWidth(220);
        if (ImGui::InputText("Your name", &collab_name_)) set_collab_name(collab_name_);
        ImGui::Spacing();
        ImGui::SeparatorText("Share this scene");
        ImGui::BeginDisabled(!editing || !project_ || prefab_stage_.has_value());
        if (kit::icon_text_button("Share this scene", kit::Icon::Globe, true)) {
            if (auto st = collab_share(); !st.ok())
                collab_error_ = st.error().message;
            else
                collab_error_.clear();
        }
        ImGui::EndDisabled();
        ImGui::TextWrapped(
            "You get an invite to send to your teammates (it is copied for you). They paste it below in their Studio.");
        ImGui::Spacing();
        ImGui::SeparatorText("Join a teammate");
        ImGui::SetNextItemWidth(-90);
        const bool enter = ImGui::InputTextWithHint("##invite", "Paste the invite: gamut://collab/...",
                                                    &collab_join_text_, ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if (ImGui::Button("Paste")) {
            if (const char* c = ImGui::GetClipboardText()) collab_join_text_ = c;
        }
        const bool unsaved = dirty();
        ImGui::BeginDisabled(!editing || collab_join_text_.empty() || prefab_stage_.has_value());
        bool join =
            kit::icon_text_button(unsaved && !scene_path_.empty() ? "Save and Join" : "Join", kit::Icon::Check, true) ||
            enter;
        ImGui::EndDisabled();
        if (join && !collab_join_text_.empty()) {
            Status st;
            if (unsaved && !scene_path_.empty()) st = save_scene();
            if (st.ok()) st = collab_join(collab_join_text_, !scene_path_.empty() ? false : true);
            if (!st.ok())
                collab_error_ = st.error().message;
            else {
                collab_error_.clear();
                collab_join_text_.clear();
            }
        }
        if (unsaved && scene_path_.empty())
            ImGui::TextColored(tk::kWarning, "This untitled scene has unsaved changes; joining closes it.");
        ImGui::TextDisabled(
            "Everyone needs the same project (for example from Git): the scene is shared, asset files are not.");
        if (!collab_error_.empty()) ImGui::TextColored(tk::kDanger, "%s", collab_error_.c_str());
        ImGui::End();
        return;
    }

    collab::Session& s = *collab_;
    kit::pill(s.status(), s.live() ? ui::Tone::Success : ui::Tone::Warning);
    ImGui::SameLine();
    ImGui::TextDisabled("%s", s.session_name().c_str());
    if (s.is_host()) {
        ImGui::SeparatorText("Invite");
        std::string inv = s.invite();
        ImGui::SetNextItemWidth(-130);
        ImGui::InputText("##inv", &inv, ImGuiInputTextFlags_ReadOnly);
        ImGui::SameLine();
        if (kit::icon_text_button("Copy invite", kit::Icon::Check, true)) {
            ImGui::SetClipboardText(s.invite().c_str());
            notify("Invite copied");
        }
        const auto all = s.invites();
        if (all.size() > 1 && ImGui::TreeNode("Other network addresses")) {
            for (std::size_t i = 1; i < all.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::SmallButton("Copy")) ImGui::SetClipboardText(all[i].c_str());
                ImGui::SameLine();
                ImGui::TextUnformatted(all[i].c_str());
                ImGui::PopID();
            }
            ImGui::TreePop();
        }
        ImGui::TextWrapped("Anyone with the invite can edit. Teammates outside your network need UDP port %u forwarded "
                           "to this computer, or a VPN such as Tailscale.",
                           static_cast<unsigned>(s.port()));
    }

    ImGui::SeparatorText("People");
    if (ImGui::BeginTable("##people", 4, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        for (const collab::User& u : s.users()) {
            if (!u.connected && u.id != s.me()) continue;
            ImGui::PushID(u.id);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            swatch(u.color);
            ImGui::SameLine();
            ImGui::Text("%s%s", u.name.c_str(), u.id == s.me() ? " (you)" : "");
            ImGui::TableNextColumn();
            if (s.is_host() && u.id != s.me()) {
                bool can = u.permission != collab::Permission::Viewer;
                if (ImGui::Checkbox("Can edit", &can))
                    (void)s.host()->set_permission(u.id, can ? collab::Permission::Editor : collab::Permission::Viewer);
            } else {
                ImGui::TextDisabled("%s", permission_label(u.permission));
            }
            ImGui::TableNextColumn();
            std::string what = u.presence.activity;
            if (what.empty() && !u.presence.selection.empty()) {
                const Entity e = scene_->find(u.presence.selection.front());
                const Name* n = e.is_null() ? nullptr : scene_->world().get<Name>(e);
                what = n ? "Selected " + n->value : std::string();
                if (u.presence.selection.size() > 1) what += std::format(" +{}", u.presence.selection.size() - 1);
            }
            ImGui::TextDisabled("%s", what.c_str());
            ImGui::TableNextColumn();
            if (u.id != s.me()) {
                if (u.presence.has_camera && ImGui::SmallButton("Go to")) camera_.target = u.presence.camera_position;
                kit::tooltip("Move your view to where they are looking");
                if (!u.presence.selection.empty()) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Select")) {
                        selection_ = u.presence.selection;
                        prune_selection();
                    }
                    kit::tooltip("Select what they have selected");
                }
                if (s.is_host()) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Remove")) (void)s.host()->kick(u.id);
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::SeparatorText("Activity");
    if (ImGui::BeginChild("##collablog", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() * 1.4f),
                          ImGuiChildFlags_Borders)) {
        for (const auto& l : collab_log_)
            ImGui::TextWrapped("%s", l.c_str());
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4) ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    if (kit::icon_text_button(s.is_host() ? "Stop sharing" : "Leave session", kit::Icon::Close)) collab_leave();
    ImGui::End();
}

} // namespace gamut::editor
