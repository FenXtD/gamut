// SPDX-License-Identifier: Apache-2.0
// Animation controller editor (ADR-0488): the Animation window's Edit tab. It edits a copy of the
// selected Animator's .vanim through gamut/animation/controller_edit.hpp (states, blend spaces,
// transitions and their conditions, parameters), keeps its own undo history of controller
// snapshots, shows why the controller would not load, and on Save writes the file and reloads it
// in the edit preview and the play session. Layers and bone masks are edited too (ADR-0489), and
// a node graph shows and arranges the states (ADR-0492), and the selected state's clips get an
// Events section that adds, moves, renames and deletes clip markers (ADR-0579); twists stay file
// edits.
#include "gamut/editor/editor.hpp"

#include "gamut/animation/controller_edit.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>
#include <cctype>
#include <filesystem>
#include <cmath>
#include <format>
#include <functional>

namespace gamut::editor {

using namespace scene;
namespace sfs = std::filesystem;
using animation::Controller;
using animation::MotionType;
using animation::MarkerEvents;
using animation::ParamType;

namespace {

constexpr std::size_t kMaxUndo = 128;

template <class T> Status as_status(Result<T> r) {
    if (!r) return std::move(r).error();
    return {};
}

// Controller has no operator== (its layers share machines); the saved documents compare instead.
bool same(const Controller& a, const Controller& b) {
    return json::stringify(a.to_json(), false) == json::stringify(b.to_json(), false);
}

constexpr animation::ConditionOp kNumberOps[] = {
    animation::ConditionOp::Greater, animation::ConditionOp::GreaterEqual, animation::ConditionOp::Less,
    animation::ConditionOp::LessEqual, animation::ConditionOp::Equal, animation::ConditionOp::NotEqual,
};

// A combo over the controller's parameters (filtered by type); returns true when `name` changed.
bool param_combo(const char* label, const Controller& c, std::string& name, bool floats_only, bool allow_none) {
    bool changed = false;
    if (ImGui::BeginCombo(label, name.empty() ? "(none)" : name.c_str())) {
        if (allow_none && ImGui::Selectable("(none)", name.empty())) {
            name.clear();
            changed = true;
        }
        for (const auto& p : c.parameters) {
            if (floats_only && p.type != ParamType::Float) continue;
            if (ImGui::Selectable(p.name.c_str(), p.name == name)) {
                name = p.name;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

// A clip picker: the model's clips, plus typing any name (clips may come from a clip source).
bool clip_field(const char* label, const std::vector<std::string>& clips, std::string& clip) {
    bool changed = false;
    ImGui::PushID(label);
    if (!clips.empty()) {
        if (ImGui::BeginCombo("##pick", clip.empty() ? "(empty)" : clip.c_str(), ImGuiComboFlags_NoPreview)) {
            for (const std::string& n : clips)
                if (ImGui::Selectable(n.c_str(), n == clip)) {
                    clip = n;
                    changed = true;
                }
            ImGui::EndCombo();
        }
        ImGui::SameLine(0, 2);
    }
    std::string text = clip;
    if (ImGui::InputText(label, &text, ImGuiInputTextFlags_EnterReturnsTrue) || (ImGui::IsItemDeactivatedAfterEdit() && text != clip)) {
        clip = text;
        changed = true;
    }
    if (!clip.empty() && !clips.empty() && std::find(clips.begin(), clips.end(), clip) == clips.end()) {
        ImGui::SameLine();
        ImGui::TextColored({1.0f, 0.65f, 0.25f, 1}, "not in the model");
    }
    ImGui::PopID();
    return changed;
}

std::string state_label(const Controller& c, std::int32_t i) {
    if (i < 0) return "Any State";
    if (i >= static_cast<std::int32_t>(c.states.size())) return "?";
    return c.states[static_cast<std::size_t>(i)].name;
}

} // namespace

// ---- document -------------------------------------------------------------------------------

Status Editor::open_controller(std::string_view asset_path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    auto clean = fs::sanitize_relative(asset_path);
    if (!clean) return std::move(clean).error();
    auto text = fs::read_text(db_->assets_dir() / *clean, 16u << 20);
    if (!text) return make_error(text.error().code, *clean + ": " + text.error().message);
    auto parsed = Controller::parse(*text, *clean);
    if (!parsed) return make_error(parsed.error().code, *clean + ": " + parsed.error().message);
    // A layer picked before any controller was open (select_controller_layer, --show
    // animation-edit:<n>) is kept; switching controllers starts on the base layer.
    const bool keep_layer = !ctrl_doc_ && ctrl_layer_ >= 0 && static_cast<std::size_t>(ctrl_layer_) < (*parsed)->layers.size();
    ControllerDoc doc;
    doc.path = *clean;
    doc.c = **parsed;
    ctrl_doc_ = std::move(doc);
    ctrl_layer_ = keep_layer ? ctrl_layer_ : -1;
    ctrl_graph_fit_ = true;
    ctrl_state_ = keep_layer ? ctrl_doc_->c.layers[static_cast<std::size_t>(ctrl_layer_)].machine->default_state
                             : ctrl_doc_->c.default_state;
    ctrl_message_.clear();
    return {};
}

Result<std::string> Editor::create_controller(Entity e, std::string_view relative_path) {
    if (!db_) return make_error(ErrorCode::InvalidArgument, "no project open");
    Scene& s = active_scene();
    if (play_scene_) return make_error(ErrorCode::InvalidArgument, "stop the game to create a controller");
    if (e.is_null() || !s.world().get<animation::AnimatorComponent>(e))
        return make_error(ErrorCode::InvalidArgument, "select an entity with an Animator");
    std::string rel(relative_path);
    if (rel.empty()) {
        std::string base;
        if (const Name* nm = s.world().get<Name>(e))
            for (const char ch : nm->value)
                if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '-') base += ch;
        if (base.empty()) base = "Controller";
        rel = "anim/" + base + ".vanim";
        for (int i = 2; sfs::exists(db_->assets_dir() / rel); ++i) rel = std::format("anim/{}_{}.vanim", base, i);
    } else if (!rel.ends_with(animation::kControllerExtension)) {
        rel += animation::kControllerExtension;
    }
    auto clean = fs::sanitize_relative(rel);
    if (!clean) return std::move(clean).error();
    const sfs::path file = db_->assets_dir() / *clean;
    if (sfs::exists(file)) return make_error(ErrorCode::AlreadyExists, *clean + " already exists");
    Controller c;
    c.name = *clean;
    const auto* a = s.world().get<animation::AnimatorComponent>(e);
    GAMUT_TRY_STATUS(as_status(animation::add_state(c, "Idle", a->clip)));
    GAMUT_TRY_STATUS(animation::validate(c));
    std::error_code ec;
    sfs::create_directories(file.parent_path(), ec);
    GAMUT_TRY_STATUS(fs::write_text_atomic(file, json::stringify(c.to_json(), true) + "\n"));
    (void)db_->refresh();
    auto before = capture(s, {s.uuid(e)});
    s.world().get<animation::AnimatorComponent>(e)->controller = *clean;
    record_edit("Create animation controller", std::move(before));
    GAMUT_TRY_STATUS(open_controller(*clean));
    notify("Created animation controller " + *clean);
    return *clean;
}

Status Editor::edit_controller(const std::function<Status(Controller&)>& fn) {
    if (!ctrl_doc_) return make_error(ErrorCode::InvalidArgument, "no animation controller open");
    Controller copy = ctrl_doc_->c;
    if (Status st = fn(copy); !st.ok()) {
        ctrl_message_ = st.error().message;
        return st;
    }
    if (same(copy, ctrl_doc_->c)) return {};
    ctrl_doc_->undo.push_back(std::move(ctrl_doc_->c));
    if (ctrl_doc_->undo.size() > kMaxUndo) ctrl_doc_->undo.erase(ctrl_doc_->undo.begin());
    ctrl_doc_->redo.clear();
    ctrl_doc_->c = std::move(copy);
    ctrl_doc_->dirty = true;
    ctrl_message_.clear();
    return {};
}

bool Editor::undo_controller_edit() {
    if (!ctrl_doc_ || ctrl_doc_->undo.empty()) return false;
    ctrl_doc_->redo.push_back(std::move(ctrl_doc_->c));
    ctrl_doc_->c = std::move(ctrl_doc_->undo.back());
    ctrl_doc_->undo.pop_back();
    ctrl_doc_->dirty = true;
    return true;
}

bool Editor::redo_controller_edit() {
    if (!ctrl_doc_ || ctrl_doc_->redo.empty()) return false;
    ctrl_doc_->undo.push_back(std::move(ctrl_doc_->c));
    ctrl_doc_->c = std::move(ctrl_doc_->redo.back());
    ctrl_doc_->redo.pop_back();
    ctrl_doc_->dirty = true;
    return true;
}

std::string Editor::controller_problem() const {
    if (!ctrl_doc_) return {};
    const Status st = animation::validate(ctrl_doc_->c);
    return st.ok() ? std::string() : st.error().message;
}

Status Editor::save_controller() {
    if (!ctrl_doc_ || !db_) return make_error(ErrorCode::InvalidArgument, "no animation controller open");
    if (const std::string problem = controller_problem(); !problem.empty())
        return make_error(ErrorCode::InvalidArgument, "not saved, the controller would not load: " + problem);
    const sfs::path file = db_->assets_dir() / ctrl_doc_->path;
    GAMUT_TRY_STATUS(fs::write_text_atomic(file, json::stringify(ctrl_doc_->c.to_json(), true) + "\n"));
    ctrl_doc_->dirty = false;
    if (play_animation_) play_animation_->reload_controllers();
    if (anim_backup_) {
        const Entity target = animation_preview_target();
        if (!target.is_null()) (void)begin_animation_preview(target); // the preview reads the file
    }
    notify("Saved " + ctrl_doc_->path);
    return {};
}

void Editor::close_controller() {
    ctrl_doc_.reset();
    ctrl_message_.clear();
}

// ---- drawing --------------------------------------------------------------------------------

void Editor::draw_controller_editor(Entity e, const std::string& path) {
    if (!ctrl_doc_ || ctrl_doc_->path != path) {
        if (ctrl_doc_ && ctrl_doc_->dirty) {
            ImGui::TextColored({1.0f, 0.65f, 0.25f, 1}, "%s has unsaved edits.", ctrl_doc_->path.c_str());
            if (ImGui::Button("Save It")) (void)save_controller();
            ImGui::SameLine();
            if (ImGui::Button("Discard")) close_controller();
            return;
        }
        if (Status st = open_controller(path); !st.ok()) {
            ImGui::TextColored({1.0f, 0.4f, 0.35f, 1}, "%s", st.error().message.c_str());
            return;
        }
    }
    ControllerDoc& doc = *ctrl_doc_;
    if (doc.clips.empty() && db_) {
        animation::AnimationSystem probe(animation::AnimationSettings{.provider = assets::animation_provider(*db_)});
        doc.clips = probe.clips(active_scene(), e);
    }
    // Draw from a snapshot: an edit replaces doc.c's vectors, which would leave the references
    // below dangling for the rest of the frame.
    const Controller whole = doc.c;
    if (ctrl_layer_ >= static_cast<std::int32_t>(whole.layers.size()) ||
        (ctrl_layer_ >= 0 && !whole.layers[static_cast<std::size_t>(ctrl_layer_)].machine))
        ctrl_layer_ = -1;

    const std::int32_t layer = ctrl_layer_;
    // What the preview or the running game plays now, for the graph (base layer only).
    ctrl_live_state_.clear();
    ctrl_live_previous_.clear();
    if (layer < 0)
        if (animation::AnimationSystem* sys = animation_inspected()) {
            const animation::ControllerStatus st = sys->controller_status(active_scene(), e);
            if (st.valid && st.controller == path) {
                ctrl_live_state_ = st.state;
                ctrl_live_previous_ = st.previous_state;
                ctrl_live_time_ = st.normalized_time;
            }
        }
    // Wide panels: the graph fills the left from just under the tabs and the toolbar, layer picker
    // and details scroll on the right (ADR-0492, ADR-0712: with the toolbar above it the graph of a
    // bottom-docked panel shrank to a 60 px strip with its nodes outside the clickable canvas).
    // Narrow or short panels stack a fixed-height graph under the layer picker.
    const Controller& c = layer < 0 ? whole : *whole.layers[static_cast<std::size_t>(layer)].machine;
    const ImVec2 pane = ImGui::GetContentRegionAvail();
    const bool side = pane.x >= 640.0f && pane.y >= 160.0f;
    struct EndChildOnExit {
        bool on;
        ~EndChildOnExit() {
            if (on) ImGui::EndChild();
        }
    } details_child{side};
    if (side) {
        ImGui::BeginChild("##ctrlgraphpane", ImVec2(std::floor(pane.x * 0.56f), 0), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        draw_controller_graph(c, layer, true);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("##ctrldetails", ImVec2(0, 0));
    }

    // toolbar
    ImGui::BeginDisabled(!doc.dirty);
    if (ImGui::Button("Save")) {
        if (Status st = save_controller(); !st.ok()) ctrl_message_ = st.error().message;
    }
    ImGui::SameLine();
    if (ImGui::Button("Revert")) {
        const std::string p = doc.path;
        close_controller();
        (void)open_controller(p);
        ImGui::EndDisabled();
        return;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(doc.undo.empty());
    if (ImGui::Button("Undo")) (void)undo_controller_edit();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(doc.redo.empty());
    if (ImGui::Button("Redo")) (void)redo_controller_edit();
    ImGui::EndDisabled();
    if (doc.dirty) {
        ImGui::SameLine();
        ImGui::TextDisabled("unsaved");
    }
    if (const std::string problem = controller_problem(); !problem.empty())
        ImGui::TextColored({1.0f, 0.4f, 0.35f, 1}, "Will not load: %s", problem.c_str());
    if (!ctrl_message_.empty()) ImGui::TextColored({1.0f, 0.65f, 0.25f, 1}, "%s", ctrl_message_.c_str());

    // Edits of the whole controller (parameters, layers) and of the machine being shown (the base
    // states or a layer's).
    auto apply_base = [&](auto&& fn) { (void)edit_controller(std::forward<decltype(fn)>(fn)); };
    auto apply = [&](auto&& fn) {
        (void)edit_controller([&](Controller& x) { return animation::edit_machine(x, layer, fn); });
    };
    // Drags write straight into the document while held and become one undo step on release.
    auto live_on = [&](std::int32_t target, auto&& fn) {
        controller_live_edit([&](Controller& x) {
            (void)animation::edit_machine(x, target, [&](Controller& m) {
                fn(m);
                return Status{};
            });
        });
    };
    auto live = [&](auto&& fn) { live_on(layer, fn); };
    auto live_base = [&](auto&& fn) { live_on(-1, fn); };

    // layer picker: the base state machine or one of the layers
    const char* const shown = layer < 0 ? "Base Layer" : whole.layers[static_cast<std::size_t>(layer)].name.c_str();
    ImGui::SetNextItemWidth(180);
    if (ImGui::BeginCombo("Layer", shown)) {
        if (ImGui::Selectable("Base Layer", layer < 0)) {
            ctrl_layer_ = -1;
            ctrl_state_ = whole.default_state;
        }
        for (std::int32_t li = 0; li < static_cast<std::int32_t>(whole.layers.size()); ++li)
            if (whole.layers[static_cast<std::size_t>(li)].machine &&
                ImGui::Selectable(std::format("{}##layer{}", whole.layers[static_cast<std::size_t>(li)].name, li).c_str(), li == layer)) {
                ctrl_layer_ = li;
                ctrl_state_ = whole.layers[static_cast<std::size_t>(li)].machine->default_state;
            }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button("Add Layer")) {
        std::int32_t made = -1;
        apply_base([&](Controller& x) -> Status {
            auto r = animation::add_layer(x, animation::unique_layer_name(x, "Layer"));
            if (!r) return std::move(r).error();
            made = *r;
            return {};
        });
        if (made >= 0) {
            ctrl_layer_ = made;
            ctrl_state_ = 0;
        }
    }
    if (!side) {
        if (ImGui::CollapsingHeader("Graph##edit", ImGuiTreeNodeFlags_DefaultOpen)) draw_controller_graph(c, layer, false);
        else ctrl_graph_screen_.clear();
    }
    if (!ctrl_doc_) return;
    if (layer >= 0) draw_controller_layer(e, whole, layer);
    if (ctrl_layer_ != layer) return; // switched or removed this frame
    ctrl_state_ = std::clamp(ctrl_state_, 0, std::max(0, static_cast<std::int32_t>(c.states.size()) - 1));

    // states
    if (ImGui::CollapsingHeader("States##edit", ImGuiTreeNodeFlags_DefaultOpen)) {
        for (std::int32_t i = 0; i < static_cast<std::int32_t>(c.states.size()); ++i) {
            const auto& st = c.states[static_cast<std::size_t>(i)];
            const char* kind = st.motion == MotionType::Clip ? (st.clip.empty() ? "empty" : st.clip.c_str())
                               : st.motion == MotionType::Blend1D ? "1D blend"
                                                                  : "2D blend";
            if (ImGui::Selectable(std::format("{}{}  ({})##s{}", st.name, i == c.default_state ? "  [default]" : "", kind, i).c_str(),
                                  i == ctrl_state_))
                ctrl_state_ = i;
        }
        if (ImGui::Button("Add State")) {
            std::int32_t added = -1;
            apply([&](Controller& x) -> Status {
                auto r = animation::add_state(x, animation::unique_state_name(x, "State"));
                if (!r) return std::move(r).error();
                added = *r;
                return {};
            });
            if (added >= 0) ctrl_state_ = added;
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(c.states.size() <= 1);
        if (ImGui::Button("Delete State")) apply([&](Controller& x) { return animation::remove_state(x, ctrl_state_); });
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(ctrl_state_ == c.default_state);
        if (ImGui::Button("Make Default")) apply([&](Controller& x) { return animation::set_default_state(x, ctrl_state_); });
        ImGui::EndDisabled();
    }
    if (ctrl_state_ < 0 || ctrl_state_ >= static_cast<std::int32_t>(c.states.size())) return;
    const std::int32_t si = ctrl_state_;
    const auto& st = c.states[static_cast<std::size_t>(si)];

    if (ImGui::CollapsingHeader(std::format("State: {}###statedetails", st.name).c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::PushID("state");
        std::string name = st.name;
        if (ImGui::InputText("Name", &name, ImGuiInputTextFlags_EnterReturnsTrue) || (ImGui::IsItemDeactivatedAfterEdit() && name != st.name))
            apply([&](Controller& x) { return animation::rename_state(x, si, name); });
        int motion = static_cast<int>(st.motion);
        if (ImGui::Combo("Motion", &motion, "Clip\0Blend 1D\0Blend 2D\0")) {
            std::string px = st.param_x, py = st.param_y;
            for (const auto& p : c.parameters)
                if (p.type == ParamType::Float) {
                    if (px.empty()) px = p.name;
                    else if (py.empty() && p.name != px) py = p.name;
                }
            apply([&](Controller& x) { return animation::set_state_motion(x, si, static_cast<MotionType>(motion), px, py); });
        }
        if (st.motion == MotionType::Clip) {
            std::string clip = st.clip;
            if (clip_field("Clip", doc.clips, clip))
                apply([&](Controller& x) {
                    x.states[static_cast<std::size_t>(si)].clip = clip;
                    return Status{};
                });
        } else {
            const bool two = st.motion == MotionType::Blend2D;
            std::string px = st.param_x, py = st.param_y;
            if (param_combo(two ? "X Parameter" : "Parameter", c, px, true, false))
                apply([&](Controller& x) {
                    x.states[static_cast<std::size_t>(si)].param_x = px;
                    return Status{};
                });
            if (two && param_combo("Y Parameter", c, py, true, false))
                apply([&](Controller& x) {
                    x.states[static_cast<std::size_t>(si)].param_y = py;
                    return Status{};
                });
            for (std::size_t p = 0; p < st.points.size(); ++p) {
                ImGui::PushID(static_cast<int>(p));
                const auto& bp = st.points[p];
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.4f);
                std::string clip = bp.clip;
                if (clip_field("##clip", doc.clips, clip))
                    apply([&](Controller& x) {
                        x.states[static_cast<std::size_t>(si)].points[p].clip = clip;
                        return Status{};
                    });
                ImGui::SameLine();
                ImGui::SetNextItemWidth(two ? 110.0f : 60.0f);
                float at[2] = {bp.at.x, bp.at.y};
                if (two) ImGui::DragFloat2("##at", at, 0.01f);
                else ImGui::DragFloat("##at", at, 0.01f);
                const bool released = ImGui::IsItemDeactivatedAfterEdit();
                live([&](Controller& x) { x.states[static_cast<std::size_t>(si)].points[p].at = {at[0], at[1]}; });
                if (released && !two) { // 1D thresholds stay sorted (the format requires it)
                    (void)animation::edit_machine(doc.c, layer, [&](Controller& m) {
                        auto& pts = m.states[static_cast<std::size_t>(si)].points;
                        std::stable_sort(pts.begin(), pts.end(),
                                         [](const animation::BlendPoint& a, const animation::BlendPoint& b) { return a.at.x < b.at.x; });
                        return Status{};
                    });
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("x")) apply([&](Controller& x) { return animation::remove_blend_point(x, si, p); });
                ImGui::PopID();
            }
            if (ImGui::Button("Add Point")) {
                const float next = st.points.empty() ? 0.0f : st.points.back().at.x + 1.0f;
                const std::string clip = doc.clips.empty() ? std::string() : doc.clips.front();
                apply([&](Controller& x) { return animation::add_blend_point(x, si, clip, {next, 0.0f}); });
            }
        }
        float speed = st.speed;
        ImGui::DragFloat("Speed", &speed, 0.01f, -10.0f, 10.0f, "%.2f");
        live([&](Controller& x) { x.states[static_cast<std::size_t>(si)].speed = speed; });
        std::string sp = st.speed_parameter;
        if (param_combo("Speed Parameter", c, sp, true, true))
            apply([&](Controller& x) {
                x.states[static_cast<std::size_t>(si)].speed_parameter = sp;
                return Status{};
            });
        bool loop = st.loop, root = st.root_motion;
        if (ImGui::Checkbox("Loop", &loop))
            apply([&](Controller& x) {
                x.states[static_cast<std::size_t>(si)].loop = loop;
                x.states[static_cast<std::size_t>(si)].loop_explicit = loop;
                return Status{};
            });
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(st.loop && !st.loop_explicit ? "Follows the clip's Loop import setting; click twice to always loop"
                                                           : "Set on this state; overrides the clip's Loop import setting");
        ImGui::SameLine();
        if (ImGui::Checkbox("Root Motion", &root))
            apply([&](Controller& x) {
                x.states[static_cast<std::size_t>(si)].root_motion = root;
                return Status{};
            });
        {
            ImGui::SameLine();
            bool sync = st.sync_markers;
            if (ImGui::Checkbox("Sync Markers", &sync))
                apply([&](Controller& x) {
                    x.states[static_cast<std::size_t>(si)].sync_markers = sync;
                    return Status{};
                });
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(st.motion == MotionType::Clip
                                      ? "Cross-fades to and from other synced states start at the same place between "
                                        "the markers they share (foot_l, foot_r...), so feet stay together"
                                      : "Line the clips up by the markers they share (foot_l, foot_r...) instead of by "
                                        "normalized time, so feet plant together while blending and cross-fading");
        }
        {
            static constexpr const char* kEventModes[] = {"Leading Clip", "All Clips", "None"};
            int mode = static_cast<int>(st.events);
            ImGui::SetNextItemWidth(130.0f);
            if (ImGui::Combo("Marker Events", &mode, kEventModes, 3))
                apply([&](Controller& x) {
                    x.states[static_cast<std::size_t>(si)].events = static_cast<MarkerEvents>(mode);
                    return Status{};
                });
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Leading Clip: the heaviest clip's markers speak for the blend, one footstep per foot.\n"
                                  "All Clips: every weighted clip reports its markers at its weight; a name two clips\n"
                                  "share fires once per update.\nNone: this state fires no events.");
        }
        ImGui::PopID();
    }
    draw_controller_events(whole, st);

    // transitions out of the selected state, then the any-state transitions into it
    if (ImGui::CollapsingHeader("Transitions##edit", ImGuiTreeNodeFlags_DefaultOpen)) {
        auto draw_transition = [&](std::int32_t ti) {
            const auto& t = c.transitions[static_cast<std::size_t>(ti)];
            ImGui::PushID(ti);
            ImGui::SeparatorText(std::format("{} -> {}", state_label(c, t.from), state_label(c, t.to)).c_str());
            if (ImGui::BeginCombo("To", state_label(c, t.to).c_str())) {
                for (std::int32_t k = 0; k < static_cast<std::int32_t>(c.states.size()); ++k)
                    if (ImGui::Selectable(state_label(c, k).c_str(), k == t.to))
                        apply([&](Controller& x) {
                            x.transitions[static_cast<std::size_t>(ti)].to = k;
                            return Status{};
                        });
                ImGui::EndCombo();
            }
            float dur = t.duration;
            ImGui::DragFloat("Fade (s)", &dur, 0.01f, 0.0f, 10.0f, "%.2f");
            live([&](Controller& x) { x.transitions[static_cast<std::size_t>(ti)].duration = std::max(0.0f, dur); });
            bool has_exit = t.exit_time >= 0;
            if (ImGui::Checkbox("Exit Time", &has_exit))
                apply([&](Controller& x) {
                    x.transitions[static_cast<std::size_t>(ti)].exit_time = has_exit ? 1.0f : -1.0f;
                    return Status{};
                });
            if (has_exit) {
                ImGui::SameLine();
                ImGui::SetNextItemWidth(80);
                float ex = t.exit_time;
                ImGui::DragFloat("##exit", &ex, 0.01f, 0.0f, 10.0f, "%.2f");
                live([&](Controller& x) { x.transitions[static_cast<std::size_t>(ti)].exit_time = std::max(0.0f, ex); });
            }
            bool inertial = t.inertial;
            if (ImGui::Checkbox("Inertial", &inertial))
                apply([&](Controller& x) {
                    x.transitions[static_cast<std::size_t>(ti)].inertial = inertial;
                    return Status{};
                });
            for (std::size_t ci = 0; ci < t.conditions.size(); ++ci) {
                const auto& cond = t.conditions[ci];
                ImGui::PushID(static_cast<int>(ci));
                const std::int32_t pi = c.find_parameter(cond.parameter);
                const ParamType type = pi >= 0 ? c.parameters[static_cast<std::size_t>(pi)].type : ParamType::Float;
                ImGui::TextUnformatted(cond.parameter.c_str());
                ImGui::SameLine();
                ImGui::SetNextItemWidth(70);
                if (type == ParamType::Trigger) {
                    ImGui::TextDisabled("fired");
                } else if (type == ParamType::Bool) {
                    int v = cond.op == animation::ConditionOp::False ? 1 : 0;
                    if (ImGui::Combo("##op", &v, "is true\0is false\0"))
                        apply([&](Controller& x) {
                            x.transitions[static_cast<std::size_t>(ti)].conditions[ci].op =
                                v ? animation::ConditionOp::False : animation::ConditionOp::True;
                            return Status{};
                        });
                } else {
                    if (ImGui::BeginCombo("##op", std::string(animation::condition_op_name(cond.op)).c_str())) {
                        for (const auto op : kNumberOps)
                            if (ImGui::Selectable(std::string(animation::condition_op_name(op)).c_str(), op == cond.op))
                                apply([&](Controller& x) {
                                    x.transitions[static_cast<std::size_t>(ti)].conditions[ci].op = op;
                                    return Status{};
                                });
                        ImGui::EndCombo();
                    }
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(70);
                    float v = cond.value;
                    ImGui::DragFloat("##v", &v, 0.01f);
                    live([&](Controller& x) { x.transitions[static_cast<std::size_t>(ti)].conditions[ci].value = v; });
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("x")) apply([&](Controller& x) { return animation::remove_condition(x, ti, ci); });
                ImGui::PopID();
            }
            if (!c.parameters.empty()) {
                ImGui::SetNextItemWidth(140);
                if (ImGui::BeginCombo("##addcond", "+ Condition")) {
                    for (std::int32_t pi = 0; pi < static_cast<std::int32_t>(c.parameters.size()); ++pi)
                        if (ImGui::Selectable(c.parameters[static_cast<std::size_t>(pi)].name.c_str()))
                            apply([&](Controller& x) { return animation::add_condition(x, ti, pi); });
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
            }
            if (ImGui::Button("Remove Transition")) apply([&](Controller& x) { return animation::remove_transition(x, ti); });
            ImGui::PopID();
        };
        bool any = false;
        for (std::int32_t ti = 0; ti < static_cast<std::int32_t>(c.transitions.size()); ++ti)
            if (c.transitions[static_cast<std::size_t>(ti)].from == si) {
                draw_transition(ti);
                any = true;
            }
        for (std::int32_t ti = 0; ti < static_cast<std::int32_t>(c.transitions.size()); ++ti)
            if (c.transitions[static_cast<std::size_t>(ti)].from < 0 && c.transitions[static_cast<std::size_t>(ti)].to == si) {
                draw_transition(ti);
                any = true;
            }
        if (!any) ImGui::TextDisabled("No transitions: %s plays until a script changes it.", st.name.c_str());
        ImGui::BeginDisabled(c.states.size() < 2);
        if (ImGui::Button("Add Transition")) {
            const std::int32_t to = si == 0 ? 1 : 0;
            apply([&](Controller& x) { return as_status(animation::add_transition(x, si, to)); });
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(c.parameters.empty());
        if (ImGui::Button("Add Any-State Transition Here")) {
            // An any-state transition needs a condition: start with the first trigger or bool.
            std::int32_t pick = 0;
            for (std::int32_t pi = 0; pi < static_cast<std::int32_t>(c.parameters.size()); ++pi)
                if (c.parameters[static_cast<std::size_t>(pi)].type == ParamType::Trigger ||
                    c.parameters[static_cast<std::size_t>(pi)].type == ParamType::Bool) {
                    pick = pi;
                    break;
                }
            apply([&](Controller& x) -> Status {
                auto r = animation::add_transition(x, -1, si);
                if (!r) return std::move(r).error();
                return animation::add_condition(x, *r, pick);
            });
        }
        ImGui::EndDisabled();
    }

    // parameters
    if (ImGui::CollapsingHeader("Parameters##edit", ImGuiTreeNodeFlags_DefaultOpen)) {
        for (std::int32_t pi = 0; pi < static_cast<std::int32_t>(c.parameters.size()); ++pi) {
            const auto& p = c.parameters[static_cast<std::size_t>(pi)];
            ImGui::PushID(pi);
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.4f);
            std::string name = p.name;
            if (ImGui::InputText("##name", &name, ImGuiInputTextFlags_EnterReturnsTrue) || (ImGui::IsItemDeactivatedAfterEdit() && name != p.name))
                apply_base([&](Controller& x) { return animation::rename_parameter(x, pi, name); });
            ImGui::SameLine();
            ImGui::TextDisabled("%s", std::string(animation::param_type_name(p.type)).c_str());
            if (p.type == ParamType::Float || p.type == ParamType::Int || p.type == ParamType::Bool) {
                ImGui::SameLine();
                ImGui::SetNextItemWidth(70);
                float v = p.default_value;
                bool commit = false;
                if (p.type == ParamType::Bool) {
                    bool b = v != 0.0f;
                    if (ImGui::Checkbox("##def", &b)) {
                        v = b ? 1.0f : 0.0f;
                        commit = true;
                    }
                } else {
                    ImGui::DragFloat("##def", &v, p.type == ParamType::Int ? 1.0f : 0.01f, 0, 0, p.type == ParamType::Int ? "%.0f" : "%.2f");
                    const bool is_int = p.type == ParamType::Int;
                    live_base([&](Controller& x) { x.parameters[static_cast<std::size_t>(pi)].default_value = is_int ? std::round(v) : v; });
                }
                if (commit)
                    apply_base([&](Controller& x) {
                        x.parameters[static_cast<std::size_t>(pi)].default_value =
                            p.type == ParamType::Int ? std::round(v) : v;
                        return Status{};
                    });
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) apply_base([&](Controller& x) { return animation::remove_parameter(x, pi); });
            ImGui::PopID();
        }
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.4f);
        ImGui::InputTextWithHint("##newparam", "new parameter", &ctrl_new_param_);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80);
        ImGui::Combo("##newtype", &ctrl_new_param_type_, "Float\0Int\0Bool\0Trigger\0");
        ImGui::SameLine();
        if (ImGui::Button("Add Parameter")) {
            const std::string base = ctrl_new_param_.empty() ? std::string("param") : ctrl_new_param_;
            apply_base([&](Controller& x) {
                return as_status(animation::add_parameter(x, animation::unique_parameter_name(x, base),
                                                          static_cast<ParamType>(ctrl_new_param_type_)));
            });
            if (ctrl_message_.empty()) ctrl_new_param_.clear();
        }
    }
    ImGui::TextDisabled("Save writes %s; the preview and a running game pick it up.", doc.path.c_str());
}

Status Editor::link_controller_states(std::int32_t from, std::int32_t to) {
    if (!ctrl_doc_) return make_error(ErrorCode::InvalidArgument, "no controller is open");
    const std::int32_t layer = ctrl_layer_;
    return edit_controller([&](Controller& x) {
        return animation::edit_machine(x, layer, [&](Controller& m) -> Status {
            if (to < 0) return make_error(ErrorCode::InvalidArgument, "a transition cannot go to Any State");
            auto r = animation::add_transition(m, from, to);
            if (!r) return std::move(r).error();
            if (from >= 0) return {};
            // An any-state transition needs a condition: start with the first trigger or bool.
            std::int32_t pick = -1;
            for (std::int32_t pi = 0; pi < static_cast<std::int32_t>(m.parameters.size()); ++pi)
                if (m.parameters[static_cast<std::size_t>(pi)].type == ParamType::Trigger ||
                    m.parameters[static_cast<std::size_t>(pi)].type == ParamType::Bool) {
                    pick = pi;
                    break;
                }
            if (pick < 0 && !m.parameters.empty()) pick = 0;
            if (pick < 0) return make_error(ErrorCode::InvalidArgument, "an Any State transition needs a parameter to test; add one first");
            return animation::add_condition(m, *r, pick);
        });
    });
}

void Editor::set_controller_graph_selection(std::vector<std::int32_t> states) {
    std::sort(states.begin(), states.end());
    states.erase(std::unique(states.begin(), states.end()), states.end());
    ctrl_graph_sel_ = std::move(states);
    ctrl_graph_transition_ = -1;
    if (!ctrl_graph_sel_.empty()) {
        auto it = std::find_if(ctrl_graph_sel_.begin(), ctrl_graph_sel_.end(), [](std::int32_t i) { return i >= 0; });
        if (it != ctrl_graph_sel_.end()) ctrl_state_ = *it;
    }
}

Status Editor::delete_controller_graph_selection() {
    if (!ctrl_doc_) return make_error(ErrorCode::InvalidArgument, "no controller is open");
    const std::int32_t layer = ctrl_layer_;
    if (ctrl_graph_transition_ >= 0) {
        const std::int32_t t = ctrl_graph_transition_;
        const Status st = edit_controller([&](Controller& x) {
            return animation::edit_machine(x, layer, [&](Controller& m) { return animation::remove_transition(m, t); });
        });
        if (st.ok()) ctrl_graph_transition_ = -1;
        return st;
    }
    std::vector<std::int32_t> doomed;
    for (const std::int32_t i : ctrl_graph_sel_)
        if (i >= 0) doomed.push_back(i); // Any State cannot be deleted
    if (doomed.empty()) return make_error(ErrorCode::InvalidArgument, "nothing deletable is selected");
    const Status st = edit_controller([&](Controller& x) {
        return animation::edit_machine(x, layer, [&](Controller& m) -> Status {
            if (doomed.size() >= m.states.size()) return make_error(ErrorCode::InvalidArgument, "a state machine keeps at least one state");
            // highest first so the lower indices stay valid
            for (auto it = doomed.rbegin(); it != doomed.rend(); ++it)
                if (Status r = animation::remove_state(m, *it); !r.ok()) return r;
            return {};
        });
    });
    if (st.ok()) {
        ctrl_graph_sel_.clear();
        ctrl_state_ = 0;
    } else {
        ctrl_message_ = std::string(st.error().message);
    }
    return st;
}

Status Editor::copy_controller_graph_selection() {
    if (!ctrl_doc_) return make_error(ErrorCode::InvalidArgument, "no controller is open");
    const Controller& whole = ctrl_doc_->c;
    const Controller* m = &whole;
    if (ctrl_layer_ >= 0) {
        if (static_cast<std::size_t>(ctrl_layer_) >= whole.layers.size() || !whole.layers[static_cast<std::size_t>(ctrl_layer_)].machine)
            return make_error(ErrorCode::InvalidArgument, "no such layer");
        m = whole.layers[static_cast<std::size_t>(ctrl_layer_)].machine.get();
    }
    std::vector<std::int32_t> picked;
    for (const std::int32_t i : ctrl_graph_sel_)
        if (i >= 0) picked.push_back(i); // Any State is not a state
    if (picked.empty() && ctrl_state_ >= 0 && static_cast<std::size_t>(ctrl_state_) < m->states.size()) picked.push_back(ctrl_state_);
    if (picked.empty()) return make_error(ErrorCode::InvalidArgument, "no state is selected");
    ctrl_clipboard_ = animation::copy_states(*m, picked);
    ctrl_message_ = std::format("Copied {} state{}.", ctrl_clipboard_.states.size(), ctrl_clipboard_.states.size() == 1 ? "" : "s");
    return {};
}

Status Editor::paste_controller_states(std::optional<math::Vec2> at) {
    if (!ctrl_doc_) return make_error(ErrorCode::InvalidArgument, "no controller is open");
    if (ctrl_clipboard_.empty()) return make_error(ErrorCode::InvalidArgument, "the state clipboard is empty");
    math::Vec2 offset{40.0f, 40.0f};
    if (at) {
        math::Vec2 lo{1e30f, 1e30f};
        for (const auto& st : ctrl_clipboard_.states) {
            const math::Vec2 p = st.graph.value_or(math::Vec2{});
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
        }
        offset = {at->x - lo.x, at->y - lo.y};
    }
    const std::int32_t layer = ctrl_layer_;
    std::vector<std::int32_t> added;
    const Status st = edit_controller([&](Controller& x) {
        return animation::edit_machine(x, layer, [&](Controller& m) -> Status {
            auto r = animation::paste_states(m, ctrl_clipboard_, offset);
            if (!r) return std::move(r).error();
            added = std::move(r).value();
            return {};
        });
    });
    if (!st.ok()) {
        ctrl_message_ = std::string(st.error().message);
        return st;
    }
    set_controller_graph_selection(added);
    if (!added.empty()) ctrl_state_ = added.front();
    ctrl_message_ = std::format("Pasted {} state{}.", added.size(), added.size() == 1 ? "" : "s");
    return {};
}

Status Editor::duplicate_controller_graph_selection() {
    if (Status st = copy_controller_graph_selection(); !st.ok()) return st;
    return paste_controller_states();
}

namespace {

// Where the segment from the centre of `a` towards `towards` leaves the node rectangle.
constexpr float kGraphSnap = 20.0f; // canvas units (ADR-0961)

ImVec2 rect_exit(ImVec2 centre, ImVec2 half, ImVec2 towards) {
    const float dx = towards.x - centre.x, dy = towards.y - centre.y;
    const float tx = std::abs(dx) > 1e-4f ? half.x / std::abs(dx) : 1e9f;
    const float ty = std::abs(dy) > 1e-4f ? half.y / std::abs(dy) : 1e9f;
    const float t = std::min({tx, ty, 1.0f});
    return {centre.x + dx * t, centre.y + dy * t};
}

} // namespace

void Editor::draw_controller_graph(const Controller& c, std::int32_t layer, bool fill) {
    ImGuiIO& io = ImGui::GetIO();
    const auto n = static_cast<std::int32_t>(c.states.size());
    if (ctrl_graph_layer_ != layer) { // a different machine: frame it
        ctrl_graph_layer_ = layer;
        ctrl_graph_fit_ = true;
        ctrl_link_from_ = -2;
    }
    const float zoom = ctrl_graph_zoom_;
    const ImVec2 node{animation::kGraphNodeSize.x * zoom, animation::kGraphNodeSize.y * zoom};
    // Side by side the canvas fills its pane; stacked it is a fixed 260 px.
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const ImVec2 size{std::max(avail.x, 200.0f), fill ? std::max(avail.y, 60.0f) : 260.0f};
    const ImVec2 top = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##ctrlgraph", size,
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight | ImGuiButtonFlags_MouseButtonMiddle);
    const bool hovered = ImGui::IsItemHovered();
    const bool activated = ImGui::IsItemActivated();
    const bool active = ImGui::IsItemActive();
    const bool deactivated = ImGui::IsItemDeactivated();
    auto canvas = [&](std::int32_t i) { return i < 0 ? animation::any_state_position(c) : animation::graph_position(c, i); };
    if (ctrl_graph_fit_) {
        // Frame All: every node in view, at 25-100% zoom, with a margin.
        math::Vec2 lo = canvas(-1), hi = lo;
        for (std::int32_t i = 0; i < n; ++i) {
            const math::Vec2 p = canvas(i);
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
        }
        hi = {hi.x + animation::kGraphNodeSize.x, hi.y + animation::kGraphNodeSize.y};
        const float zx = (size.x - 24.0f) / std::max(hi.x - lo.x, 1.0f), zy = (size.y - 24.0f) / std::max(hi.y - lo.y, 1.0f);
        ctrl_graph_zoom_ = std::clamp(std::min(zx, zy), 0.25f, 1.0f);
        ctrl_graph_pan_ = {(size.x - (hi.x - lo.x) * ctrl_graph_zoom_) * 0.5f - lo.x * ctrl_graph_zoom_,
                           (size.y - (hi.y - lo.y) * ctrl_graph_zoom_) * 0.5f - lo.y * ctrl_graph_zoom_};
        ctrl_graph_fit_ = false;
        return; // lay out with the new view next frame
    }
    if (hovered && io.MouseWheel != 0.0f) {
        const float old = ctrl_graph_zoom_;
        ctrl_graph_zoom_ = std::clamp(old * (io.MouseWheel > 0 ? 1.12f : 1.0f / 1.12f), 0.3f, 2.0f);
        const float mx = io.MousePos.x - top.x, my = io.MousePos.y - top.y;
        ctrl_graph_pan_ = {mx - (mx - ctrl_graph_pan_.x) * (ctrl_graph_zoom_ / old), my - (my - ctrl_graph_pan_.y) * (ctrl_graph_zoom_ / old)};
    }
    const ImVec2 origin{top.x + ctrl_graph_pan_.x, top.y + ctrl_graph_pan_.y};
    auto at = [&](std::int32_t i) {
        const math::Vec2 p = canvas(i);
        return ImVec2{origin.x + p.x * zoom, origin.y + p.y * zoom};
    };
    ctrl_graph_screen_.assign(static_cast<std::size_t>(n) + 1, math::Vec4{});
    for (std::int32_t i = -1; i < n; ++i) {
        const ImVec2 p = at(i);
        ctrl_graph_screen_[static_cast<std::size_t>(static_cast<std::int64_t>(i) + 1)] = {p.x, p.y, node.x, node.y};
    }
    // topmost node under the mouse (states draw after Any State, in order)
    std::int32_t under = -2;
    if (hovered || active)
        for (std::int32_t i = n - 1; i >= -1; --i) {
            const ImVec2 p = at(i);
            if (io.MousePos.x >= p.x && io.MousePos.x < p.x + node.x && io.MousePos.y >= p.y && io.MousePos.y < p.y + node.y) {
                under = i;
                break;
            }
        }

    // The screen segment a transition draws (lanes keep A->B and B->A apart); false for loops.
    const ImVec2 half{node.x * 0.5f, node.y * 0.5f};
    auto edge_segment = [&](const animation::ControllerTransition& t, ImVec2& s0, ImVec2& e0) {
        if (t.to < 0 || t.to >= n || t.from >= n || t.from == t.to) return false;
        const ImVec2 a0 = at(t.from), b0 = at(t.to);
        ImVec2 ca{a0.x + half.x, a0.y + half.y}, cb{b0.x + half.x, b0.y + half.y};
        const float dx = cb.x - ca.x, dy = cb.y - ca.y, len = std::max(std::sqrt(dx * dx + dy * dy), 1.0f);
        const ImVec2 off{-dy / len * 5.0f, dx / len * 5.0f};
        ca = {ca.x + off.x, ca.y + off.y};
        cb = {cb.x + off.x, cb.y + off.y};
        s0 = rect_exit(ca, half, cb);
        e0 = rect_exit(cb, half, ca);
        return true;
    };
    // the transition line under the mouse (within 5 px), only off the nodes
    std::int32_t edge_under = -1;
    if ((hovered || active) && under == -2) {
        float best = 5.0f;
        for (std::size_t ti = 0; ti < c.transitions.size(); ++ti) {
            ImVec2 a, b;
            if (!edge_segment(c.transitions[ti], a, b)) continue;
            const float vx = b.x - a.x, vy = b.y - a.y, l2 = std::max(vx * vx + vy * vy, 1e-4f);
            const float u = std::clamp(((io.MousePos.x - a.x) * vx + (io.MousePos.y - a.y) * vy) / l2, 0.0f, 1.0f);
            const float px = a.x + vx * u - io.MousePos.x, py = a.y + vy * u - io.MousePos.y;
            const float d = std::sqrt(px * px + py * py);
            if (d < best) {
                best = d;
                edge_under = static_cast<std::int32_t>(ti);
            }
        }
    }
    auto picked = [&](std::int32_t i) { return std::binary_search(ctrl_graph_sel_.begin(), ctrl_graph_sel_.end(), i); };
    // states that went away (undo, delete) leave the selection
    std::erase_if(ctrl_graph_sel_, [&](std::int32_t i) { return i >= n; });
    if (ctrl_graph_transition_ >= static_cast<std::int32_t>(c.transitions.size())) ctrl_graph_transition_ = -1;

    // input: left selects / drags / boxes / completes a link, right opens a menu, middle pans
    if (ImGui::IsKeyPressed(ImGuiKey_Escape) && ctrl_link_from_ != -2) ctrl_link_from_ = -2;
    if (hovered && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F, false)) ctrl_graph_fit_ = true;
    if (hovered && !io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Delete, false) &&
        (ctrl_graph_transition_ >= 0 || !ctrl_graph_sel_.empty()))
        (void)delete_controller_graph_selection();
    if (hovered && !io.WantTextInput && io.KeyCtrl && !io.KeyShift && !io.KeyAlt) {
        if (ImGui::IsKeyPressed(ImGuiKey_C, false) && !ctrl_graph_sel_.empty()) (void)copy_controller_graph_selection();
        if (ImGui::IsKeyPressed(ImGuiKey_D, false) && !ctrl_graph_sel_.empty()) (void)duplicate_controller_graph_selection();
        if (ImGui::IsKeyPressed(ImGuiKey_V, false) && !ctrl_clipboard_.empty())
            (void)paste_controller_states(math::Vec2{(io.MousePos.x - origin.x) / zoom, (io.MousePos.y - origin.y) / zoom});
    }
    if (activated && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        if (ctrl_link_from_ != -2) {
            if (under >= 0) {
                if (const Status st = link_controller_states(ctrl_link_from_, under); st.ok()) ctrl_state_ = ctrl_link_from_ >= 0 ? ctrl_link_from_ : under;
            } else if (under == -1) {
                ctrl_message_ = "A transition cannot go to Any State.";
            }
            ctrl_link_from_ = -2;
        } else if (under != -2) {
            ctrl_graph_transition_ = -1;
            if (io.KeyCtrl || io.KeyShift) { // toggle membership, no drag
                std::vector<std::int32_t> next = ctrl_graph_sel_;
                if (picked(under)) std::erase(next, under);
                else next.push_back(under);
                set_controller_graph_selection(std::move(next));
            } else {
                if (!picked(under)) set_controller_graph_selection({under});
                if (under >= 0) ctrl_state_ = under;
                ctrl_graph_drag_ = under;
                ctrl_drag_before_ = ctrl_doc_->c;
            }
        } else if (edge_under >= 0) {
            ctrl_graph_sel_.clear();
            ctrl_graph_transition_ = edge_under;
            const auto& t = c.transitions[static_cast<std::size_t>(edge_under)];
            ctrl_state_ = t.from >= 0 ? t.from : t.to; // the details list it
        } else { // empty canvas: box selection
            ctrl_graph_boxing_ = true;
            ctrl_graph_box_from_ = {io.MousePos.x, io.MousePos.y};
            if (!io.KeyCtrl && !io.KeyShift) {
                ctrl_graph_sel_.clear();
                ctrl_graph_transition_ = -1;
            }
        }
    }
    if (active && ctrl_graph_drag_ != -2 && ImGui::IsMouseDown(ImGuiMouseButton_Left) && (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f)) {
        // every picked node moves with the one held
        const math::Vec2 d{io.MouseDelta.x / zoom, io.MouseDelta.y / zoom};
        std::vector<std::int32_t> moving = ctrl_graph_sel_;
        if (!picked(ctrl_graph_drag_)) moving = {ctrl_graph_drag_};
        (void)animation::edit_machine(ctrl_doc_->c, layer, [&](Controller& m) -> Status {
            for (const std::int32_t i : moving) {
                const math::Vec2 p = i < 0 ? animation::any_state_position(m) : animation::graph_position(m, i);
                if (Status st = animation::set_graph_position(m, i, {p.x + d.x, p.y + d.y}); !st.ok()) return st;
            }
            return {};
        });
    }
    if (active && ImGui::IsMouseDown(ImGuiMouseButton_Middle)) {
        ctrl_graph_pan_.x += io.MouseDelta.x;
        ctrl_graph_pan_.y += io.MouseDelta.y;
    }
    if (deactivated && ctrl_graph_boxing_) {
        // every node the box touches joins the selection
        const float x0 = std::min(ctrl_graph_box_from_.x, io.MousePos.x), x1 = std::max(ctrl_graph_box_from_.x, io.MousePos.x);
        const float y0 = std::min(ctrl_graph_box_from_.y, io.MousePos.y), y1 = std::max(ctrl_graph_box_from_.y, io.MousePos.y);
        std::vector<std::int32_t> next = ctrl_graph_sel_;
        if (x1 - x0 > 2.0f || y1 - y0 > 2.0f)
            for (std::int32_t i = -1; i < n; ++i) {
                const ImVec2 p = at(i);
                if (p.x < x1 && p.x + node.x > x0 && p.y < y1 && p.y + node.y > y0 && !picked(i)) next.push_back(i);
            }
        set_controller_graph_selection(std::move(next));
        ctrl_graph_boxing_ = false;
    }
    if (deactivated && ctrl_graph_drag_ != -2) {
        // snapping: the moved nodes land on the 20-unit grid (Ctrl flips the toggle)
        if (ctrl_graph_snap_ != io.KeyCtrl) {
            std::vector<std::int32_t> moving = ctrl_graph_sel_;
            if (!picked(ctrl_graph_drag_)) moving = {ctrl_graph_drag_};
            (void)animation::edit_machine(ctrl_doc_->c, layer, [&](Controller& m) -> Status {
                for (const std::int32_t i : moving) {
                    const math::Vec2 p = i < 0 ? animation::any_state_position(m) : animation::graph_position(m, i);
                    const math::Vec2 q{std::round(p.x / kGraphSnap) * kGraphSnap, std::round(p.y / kGraphSnap) * kGraphSnap};
                    if (Status st = animation::set_graph_position(m, i, q); !st.ok()) return st;
                }
                return {};
            });
        }
        // the whole move is one undo step
        if (ctrl_drag_before_ && !same(*ctrl_drag_before_, ctrl_doc_->c)) {
            ctrl_doc_->undo.push_back(std::move(*ctrl_drag_before_));
            if (ctrl_doc_->undo.size() > kMaxUndo) ctrl_doc_->undo.erase(ctrl_doc_->undo.begin());
            ctrl_doc_->redo.clear();
            ctrl_doc_->dirty = true;
        }
        ctrl_drag_before_.reset();
        ctrl_graph_drag_ = -2;
    }
    if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
        if (ctrl_link_from_ != -2) {
            ctrl_link_from_ = -2;
        } else {
            ctrl_graph_menu_ = under == -2 ? -3 : under;
            ctrl_graph_menu_at_ = {(io.MousePos.x - origin.x) / zoom, (io.MousePos.y - origin.y) / zoom};
            if (under >= 0) ctrl_state_ = under;
            ImGui::OpenPopup("##ctrlgraphmenu");
        }
    }

    // drawing
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 bottom{top.x + size.x, top.y + size.y};
    dl->PushClipRect(top, bottom, true);
    dl->AddRectFilled(top, bottom, ImGui::GetColorU32(ImGuiCol_FrameBg), 4.0f);
    const ImU32 grid = ImGui::GetColorU32(ImGuiCol_Border, 0.35f);
    const float step = 40.0f * zoom;
    for (float gx = std::fmod(ctrl_graph_pan_.x, step); gx < size.x; gx += step)
        dl->AddLine({top.x + gx, top.y}, {top.x + gx, bottom.y}, grid);
    for (float gy = std::fmod(ctrl_graph_pan_.y, step); gy < size.y; gy += step)
        dl->AddLine({top.x, top.y + gy}, {bottom.x, top.y + gy}, grid);

    const ImU32 edge = ImGui::GetColorU32(ImGuiCol_Text, 0.55f);
    const ImU32 edge_hot = IM_COL32(255, 190, 80, 255);
    const ImU32 edge_sel = IM_COL32(90, 170, 255, 255);
    for (std::size_t ti = 0; ti < c.transitions.size(); ++ti) {
        const auto& t = c.transitions[ti];
        if (t.to < 0 || t.to >= n || t.from >= n) continue;
        const auto tix = static_cast<std::int32_t>(ti);
        const bool tsel = tix == ctrl_graph_transition_;
        const ImU32 col = tsel ? edge_sel
                               : (tix == edge_under || t.from == ctrl_state_ || (t.from < 0 && t.to == ctrl_state_)) ? edge_hot : edge;
        if (t.from == t.to) { // self transition: a loop on the right edge
            const ImVec2 a0 = at(t.from);
            dl->AddCircle({a0.x + node.x, a0.y + half.y}, 10.0f, col, 16, tsel ? 2.5f : 1.5f);
            continue;
        }
        ImVec2 s, e2;
        if (!edge_segment(t, s, e2)) continue;
        dl->AddLine(s, e2, col, tsel ? 3.5f : 2.0f);
        // arrowhead at the middle so overlapping ends stay readable
        const float dx = e2.x - s.x, dy = e2.y - s.y, len = std::max(std::sqrt(dx * dx + dy * dy), 1.0f);
        const ImVec2 m{(s.x + e2.x) * 0.5f, (s.y + e2.y) * 0.5f};
        const ImVec2 d{dx / len, dy / len};
        dl->AddTriangleFilled({m.x + d.x * 7.0f, m.y + d.y * 7.0f}, {m.x - d.x * 5.0f - d.y * 5.0f, m.y - d.y * 5.0f + d.x * 5.0f},
                              {m.x - d.x * 5.0f + d.y * 5.0f, m.y - d.y * 5.0f - d.x * 5.0f}, col);
    }
    if (ctrl_link_from_ != -2 && ctrl_link_from_ < n) {
        const ImVec2 a0 = at(ctrl_link_from_);
        dl->AddLine({a0.x + half.x, a0.y + half.y}, io.MousePos, edge_hot, 2.0f);
    }
    for (std::int32_t i = -1; i < n; ++i) {
        const ImVec2 p = at(i), q{p.x + node.x, p.y + node.y};
        const bool sel = picked(i) || (ctrl_graph_sel_.empty() && ctrl_graph_transition_ < 0 && i >= 0 && i == ctrl_state_);
        ImU32 body = i < 0 ? IM_COL32(52, 120, 110, 255) : i == c.default_state ? IM_COL32(150, 92, 40, 255) : IM_COL32(70, 74, 84, 255);
        if (i == under) {
            ImVec4 f = ImGui::ColorConvertU32ToFloat4(body);
            body = ImGui::ColorConvertFloat4ToU32({std::min(f.x * 1.25f, 1.0f), std::min(f.y * 1.25f, 1.0f), std::min(f.z * 1.25f, 1.0f), 1.0f});
        }
        dl->AddRectFilled(p, q, body, 6.0f);
        dl->AddRect(p, q, sel ? IM_COL32(90, 170, 255, 255) : IM_COL32(20, 20, 24, 255), 6.0f, sel ? 2.5f : 1.0f);
        if (i >= 0 && !ctrl_live_state_.empty()) {
            // playing: a green bar of the state's normalized time; fading out: a dim outline
            const std::string& name = c.states[static_cast<std::size_t>(i)].name;
            if (name == ctrl_live_state_) {
                const float t = ctrl_live_time_ - std::floor(ctrl_live_time_);
                dl->AddRectFilled({p.x + 4.0f, q.y - 4.0f * zoom - 2.0f}, {p.x + 4.0f + (node.x - 8.0f) * t, q.y - 2.0f}, IM_COL32(90, 220, 120, 255), 2.0f);
                dl->AddRect({p.x - 3.0f, p.y - 3.0f}, {q.x + 3.0f, q.y + 3.0f}, IM_COL32(90, 220, 120, 255), 8.0f, 2.0f);
            } else if (name == ctrl_live_previous_) {
                dl->AddRect({p.x - 3.0f, p.y - 3.0f}, {q.x + 3.0f, q.y + 3.0f}, IM_COL32(90, 220, 120, 110), 8.0f, 1.5f);
            }
        }
        const std::string label = i < 0 ? std::string("Any State") : c.states[static_cast<std::size_t>(i)].name;
        const std::string sub = i < 0 ? std::string() : c.states[static_cast<std::size_t>(i)].motion == MotionType::Clip
                                                            ? c.states[static_cast<std::size_t>(i)].clip
                                                            : (c.states[static_cast<std::size_t>(i)].motion == MotionType::Blend1D ? "1D blend" : "2D blend");
        dl->PushClipRect(p, q, true);
        ImFont* font = ImGui::GetFont();
        const float fs = ImGui::GetFontSize() * std::max(zoom, 0.6f);
        const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, label.c_str());
        const bool two = !sub.empty() && zoom >= 0.6f;
        const float ty = two ? p.y + 5.0f * zoom : p.y + (node.y - ts.y) * 0.5f;
        dl->AddText(font, fs, {p.x + std::max(4.0f, (node.x - ts.x) * 0.5f), ty}, IM_COL32(240, 240, 240, 255), label.c_str());
        if (two) {
            const ImVec2 ss = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, sub.c_str());
            dl->AddText(font, fs, {p.x + std::max(4.0f, (node.x - ss.x) * 0.5f), q.y - ss.y - 5.0f * zoom}, IM_COL32(190, 190, 190, 255), sub.c_str());
        }
        dl->PopClipRect();
    }
    if (ctrl_graph_boxing_) {
        const ImVec2 b0{ctrl_graph_box_from_.x, ctrl_graph_box_from_.y};
        dl->AddRectFilled(b0, io.MousePos, IM_COL32(90, 170, 255, 40));
        dl->AddRect(b0, io.MousePos, IM_COL32(90, 170, 255, 200));
    }
    // hint, bottom-left inside the canvas
    const char* hint = ctrl_link_from_ != -2 ? "Click the target state (Esc cancels)"
                                             : "Drag to arrange or box-select - Ctrl-click adds - Del deletes - right-click links - F frames";
    const ImVec2 hs = ImGui::CalcTextSize(hint);
    dl->AddText({top.x + 6.0f, bottom.y - hs.y - 4.0f},
                ctrl_link_from_ != -2 ? IM_COL32(255, 190, 80, 255) : ImGui::GetColorU32(ImGuiCol_TextDisabled), hint);
    dl->PopClipRect();
    if (hovered && under >= 0 && ctrl_link_from_ == -2 && !active) {
        const auto& st = c.states[static_cast<std::size_t>(under)];
        ImGui::SetTooltip("%s%s", st.name.c_str(), under == c.default_state ? " (default)" : "");
    }

    // context menu
    if (ImGui::BeginPopup("##ctrlgraphmenu")) {
        const std::int32_t i = ctrl_graph_menu_;
        auto apply = [&](auto&& fn) {
            (void)edit_controller([&](Controller& x) { return animation::edit_machine(x, layer, fn); });
        };
        if (i >= -1 && i < n) {
            ImGui::BeginDisabled(n < 1 || (i < 0 && c.parameters.empty()));
            if (ImGui::MenuItem("Add Transition From Here")) ctrl_link_from_ = i;
            ImGui::EndDisabled();
            if (i >= 0) {
                ImGui::BeginDisabled(i == c.default_state);
                if (ImGui::MenuItem("Make Default")) apply([&](Controller& x) { return animation::set_default_state(x, i); });
                ImGui::EndDisabled();
                ImGui::BeginDisabled(n <= 1);
                if (ImGui::MenuItem(ctrl_graph_sel_.size() > 1 && picked(i) ? "Copy Selected States" : "Copy State", "Ctrl+C")) {
                    if (!picked(i)) set_controller_graph_selection({i});
                    (void)copy_controller_graph_selection();
                }
                if (ImGui::MenuItem(ctrl_graph_sel_.size() > 1 && picked(i) ? "Duplicate Selected States" : "Duplicate State", "Ctrl+D")) {
                    if (!picked(i)) set_controller_graph_selection({i});
                    (void)duplicate_controller_graph_selection();
                }
                if (ImGui::MenuItem(ctrl_graph_sel_.size() > 1 && picked(i) ? "Delete Selected States" : "Delete State", "Del")) {
                    if (!picked(i)) set_controller_graph_selection({i});
                    (void)delete_controller_graph_selection();
                }
                ImGui::EndDisabled();
            }
        } else {
            if (ImGui::MenuItem("Add State Here")) {
                std::int32_t added = -1;
                const math::Vec2 where{ctrl_graph_menu_at_.x - animation::kGraphNodeSize.x * 0.5f,
                                       ctrl_graph_menu_at_.y - animation::kGraphNodeSize.y * 0.5f};
                apply([&](Controller& x) -> Status {
                    auto r = animation::add_state(x, animation::unique_state_name(x, "State"));
                    if (!r) return std::move(r).error();
                    added = *r;
                    return animation::set_graph_position(x, added, where);
                });
                if (added >= 0) ctrl_state_ = added;
            }
            ImGui::BeginDisabled(ctrl_clipboard_.empty());
            if (ImGui::MenuItem("Paste States Here", "Ctrl+V")) (void)paste_controller_states(ctrl_graph_menu_at_);
            ImGui::EndDisabled();
            if (ImGui::MenuItem("Frame All", "F")) ctrl_graph_fit_ = true;
            ImGui::MenuItem("Snap to Grid", nullptr, &ctrl_graph_snap_);
        }
        ImGui::EndPopup();
    }
}

// Clip markers of the clips the selected state plays (ADR-0579). Markers belong to the whole
// controller (every layer sees them), so these are base edits whichever machine is shown.
void Editor::draw_controller_events(const Controller& whole, const animation::ControllerState& st) {
    ctrl_events_drawn_ = 0;
    std::vector<std::string> clips;
    if (st.motion == MotionType::Clip) {
        if (!st.clip.empty()) clips.push_back(st.clip);
    } else {
        for (const auto& p : st.points)
            if (!p.clip.empty() && std::find(clips.begin(), clips.end(), p.clip) == clips.end()) clips.push_back(p.clip);
    }
    if (clips.empty()) return;
    if (!ImGui::CollapsingHeader("Events###clipevents", ImGuiTreeNodeFlags_DefaultOpen)) return;
    auto apply_base = [&](auto&& fn) { (void)edit_controller(std::forward<decltype(fn)>(fn)); };
    ImGui::PushID("events");
    ImGui::TextDisabled("Fired as playback passes the point (scripts: entity:anim_events()).");
    for (const std::string& clip : clips) {
        ImGui::PushID(clip.c_str());
        const std::vector<std::size_t> idx = animation::clip_markers(whole, clip);
        if (clips.size() > 1) ImGui::SeparatorText(clip.c_str());
        // Timeline strip: one tick per normalized marker; drag a tick to move it, the live
        // playhead shows where the preview is.
        const float w = std::max(80.0f, ImGui::GetContentRegionAvail().x);
        const float h = 22.0f;
        const ImVec2 o = ImGui::GetCursorScreenPos();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(o, {o.x + w, o.y + h}, IM_COL32(40, 42, 48, 255), 3.0f);
        dl->AddRect(o, {o.x + w, o.y + h}, IM_COL32(80, 84, 96, 255), 3.0f);
        if (!ctrl_live_state_.empty() && ctrl_live_state_ == st.name) {
            const float t = ctrl_live_time_ - std::floor(ctrl_live_time_);
            dl->AddLine({o.x + t * w, o.y}, {o.x + t * w, o.y + h}, IM_COL32(120, 200, 255, 255), 1.5f);
        }
        for (const std::size_t mi : idx) {
            const animation::ControllerMarker& m = whole.markers[mi];
            if (m.at < 0) continue; // time markers need the clip length; edited in the list
            ImGui::PushID(static_cast<int>(mi));
            const float x = o.x + m.at * w;
            ImGui::SetCursorScreenPos({x - 4.0f, o.y});
            ImGui::InvisibleButton("##tick", {8.0f, h});
            const bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
            float at = m.at;
            if (ImGui::IsItemActive()) at = std::clamp((ImGui::GetIO().MousePos.x - o.x) / w, 0.0f, 1.0f);
            controller_live_edit([&](Controller& x2) { x2.markers[mi].at = at; });
            dl->AddTriangleFilled({x - 5.0f, o.y + 2.0f}, {x + 5.0f, o.y + 2.0f}, {x, o.y + 9.0f},
                                  hot ? IM_COL32(255, 220, 120, 255) : IM_COL32(240, 170, 60, 255));
            dl->AddLine({x, o.y + 2.0f}, {x, o.y + h - 2.0f}, hot ? IM_COL32(255, 220, 120, 255) : IM_COL32(240, 170, 60, 200), 1.5f);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s at %.3f", m.name.c_str(), static_cast<double>(m.at));
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos({o.x, o.y + h + ImGui::GetStyle().ItemSpacing.y});
        ImGui::Dummy({0, 0});
        for (const std::size_t mi : idx) {
            const animation::ControllerMarker& m = whole.markers[mi];
            ++ctrl_events_drawn_;
            ImGui::PushID(static_cast<int>(mi) + 100000);
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.45f);
            std::string name = m.name;
            if (ImGui::InputText("##name", &name, ImGuiInputTextFlags_EnterReturnsTrue) || (ImGui::IsItemDeactivatedAfterEdit() && name != m.name))
                apply_base([&](Controller& x2) {
                    animation::ControllerMarker v = x2.markers[mi];
                    v.name = name;
                    return animation::set_marker(x2, mi, v);
                });
            ImGui::SameLine();
            ImGui::SetNextItemWidth(std::max(60.0f, ImGui::GetContentRegionAvail().x - 30.0f));
            if (m.at >= 0) {
                float at = m.at;
                ImGui::SliderFloat("##at", &at, 0.0f, 1.0f, "%.3f");
                controller_live_edit([&](Controller& x2) { x2.markers[mi].at = std::clamp(at, 0.0f, 1.0f); });
            } else {
                float time = m.time;
                ImGui::DragFloat("##time", &time, 0.005f, 0.0f, FLT_MAX, "%.3f s");
                controller_live_edit([&](Controller& x2) { x2.markers[mi].time = std::max(0.0f, time); });
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("x")) apply_base([&](Controller& x2) { return animation::remove_marker(x2, mi); });
            ImGui::PopID();
        }
        const bool here = !ctrl_live_state_.empty() && ctrl_live_state_ == st.name;
        if (ImGui::Button(here ? "Add Event at Playhead" : "Add Event")) {
            const float at = here ? ctrl_live_time_ - std::floor(ctrl_live_time_) : 0.5f;
            apply_base([&](Controller& x2) {
                return as_status(animation::add_marker(x2, clip, animation::unique_marker_name(x2, clip, "Event"), at));
            });
        }
        ImGui::PopID();
    }
    ImGui::PopID();
}

void Editor::controller_live_edit(const std::function<void(Controller&)>& fn) {
    if (!ctrl_doc_) return;
    if (ImGui::IsItemActivated()) ctrl_drag_before_ = ctrl_doc_->c;
    const bool done = ImGui::IsItemDeactivatedAfterEdit();
    if (ImGui::IsItemActive() || done) fn(ctrl_doc_->c);
    if (done && ctrl_drag_before_ && !same(*ctrl_drag_before_, ctrl_doc_->c)) {
        ctrl_doc_->undo.push_back(std::move(*ctrl_drag_before_));
        if (ctrl_doc_->undo.size() > kMaxUndo) ctrl_doc_->undo.erase(ctrl_doc_->undo.begin());
        ctrl_doc_->redo.clear();
        ctrl_doc_->dirty = true;
    }
    if (ImGui::IsItemDeactivated()) ctrl_drag_before_.reset();
}

void Editor::draw_controller_layer(Entity e, const Controller& whole, std::int32_t layer) {
    const animation::ControllerLayer& l = whole.layers[static_cast<std::size_t>(layer)];
    auto apply_base = [&](auto&& fn) { (void)edit_controller(std::forward<decltype(fn)>(fn)); };
    ImGui::PushID("layer");
    if (ImGui::CollapsingHeader(std::format("Layer: {}###layersettings", l.name).c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
        std::string name = l.name;
        if (ImGui::InputText("Name", &name, ImGuiInputTextFlags_EnterReturnsTrue) || (ImGui::IsItemDeactivatedAfterEdit() && name != l.name))
            apply_base([&](Controller& x) { return animation::rename_layer(x, layer, name); });
        float w = l.weight;
        ImGui::SliderFloat("Weight", &w, 0.0f, 1.0f, "%.2f");
        controller_live_edit([&](Controller& x) { x.layers[static_cast<std::size_t>(layer)].weight = w; });
        std::string wp = l.weight_parameter;
        if (param_combo("Weight Parameter", whole, wp, true, true))
            apply_base([&](Controller& x) {
                x.layers[static_cast<std::size_t>(layer)].weight_parameter = wp;
                return Status{};
            });
        int blend = l.blend == animation::LayerBlend::Additive ? 1 : 0;
        if (ImGui::Combo("Blend", &blend, "Override\0Additive\0"))
            apply_base([&](Controller& x) {
                auto& xl = x.layers[static_cast<std::size_t>(layer)];
                xl.blend = blend ? animation::LayerBlend::Additive : animation::LayerBlend::Override;
                if (!blend) xl.reference = animation::AdditiveReference::FirstFrame;
                return Status{};
            });
        if (l.blend == animation::LayerBlend::Additive) {
            int ref = l.reference == animation::AdditiveReference::Rest ? 1 : 0;
            if (ImGui::Combo("Reference", &ref, "First frame\0Rest pose\0"))
                apply_base([&](Controller& x) {
                    x.layers[static_cast<std::size_t>(layer)].reference =
                        ref ? animation::AdditiveReference::Rest : animation::AdditiveReference::FirstFrame;
                    return Status{};
                });
        }
        bool sync = l.sync;
        if (ImGui::Checkbox("Sync to Base Layer", &sync))
            apply_base([&](Controller& x) {
                x.layers[static_cast<std::size_t>(layer)].sync = sync;
                return Status{};
            });
        ImGui::BeginDisabled(layer == 0);
        if (ImGui::Button("Move Up")) {
            apply_base([&](Controller& x) { return animation::move_layer(x, layer, layer - 1); });
            ctrl_layer_ = layer - 1;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(layer + 1 >= static_cast<std::int32_t>(whole.layers.size()));
        if (ImGui::Button("Move Down")) {
            apply_base([&](Controller& x) { return animation::move_layer(x, layer, layer + 1); });
            ctrl_layer_ = layer + 1;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Remove Layer")) {
            apply_base([&](Controller& x) { return animation::remove_layer(x, layer); });
            ctrl_layer_ = -1;
            ctrl_state_ = whole.default_state;
        }
    }
    if (ctrl_layer_ == layer && ImGui::CollapsingHeader("Bone Mask###bonemask", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", l.mask.empty() && l.mask_weights.empty()
                                      ? "No bones listed: the layer moves every animated bone. Pick Mask on a bone to limit it to that bone and its children."
                                      : "Each bone follows its nearest listed ancestor: Mask 1, Exclude 0, Weight in between.");
        ImGui::PopTextWrapPos();
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##maskfilter", "filter bones", &ctrl_mask_filter_);
        Scene& s = active_scene();
        std::string lower_filter = ctrl_mask_filter_;
        std::transform(lower_filter.begin(), lower_filter.end(), lower_filter.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        const auto row = [&](const std::string& bone) {
            float weight = 0.5f;
            const animation::MaskMode mode = animation::layer_mask_mode(l, bone, &weight);
            ImGui::SameLine(std::max(ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + 8.0f, ImGui::GetWindowWidth() * 0.45f));
            ImGui::SetNextItemWidth(90);
            int m = static_cast<int>(mode);
            if (ImGui::Combo("##mode", &m, "-\0Mask\0Exclude\0Weight\0"))
                apply_base([&](Controller& x) {
                    return animation::set_layer_mask(x, layer, bone, static_cast<animation::MaskMode>(m), weight);
                });
            if (mode == animation::MaskMode::Weight) {
                ImGui::SameLine();
                ImGui::SetNextItemWidth(90);
                float v = weight;
                ImGui::SliderFloat("##w", &v, 0.0f, 1.0f, "%.2f");
                controller_live_edit([&](Controller& x) { (void)animation::set_layer_mask(x, layer, bone, animation::MaskMode::Weight, v); });
            }
        };
        std::function<void(Entity)> node = [&](Entity n) {
            const Name* nm = s.world().get<Name>(n);
            if (!nm) return;
            ImGui::PushID(static_cast<int>(n.index));
            const std::string& bone = nm->value;
            if (!lower_filter.empty()) {
                std::string lower = bone;
                std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                if (lower.find(lower_filter) != std::string::npos) {
                    ImGui::TextUnformatted(bone.c_str());
                    row(bone);
                }
                for (const Entity ch : s.children(n)) node(ch);
            } else {
                const auto kids = s.children(n);
                const bool open = ImGui::TreeNodeEx(bone.c_str(), (kids.empty() ? ImGuiTreeNodeFlags_Leaf : 0) |
                                                                      ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth);
                row(bone);
                if (open) {
                    for (const Entity ch : kids) node(ch);
                    ImGui::TreePop();
                }
            }
            ImGui::PopID();
        };
        for (const Entity ch : s.children(e)) node(ch);
        // Listed names that are not bones of this character (typos, another rig).
        std::vector<std::string> missing;
        const auto check = [&](const std::string& bone) {
            if (s.find_by_name(bone).is_null()) missing.push_back(bone);
        };
        for (const auto& n : l.mask) check(n);
        for (const auto& n : l.exclude) check(n);
        for (const auto& [n, w] : l.mask_weights) check(n);
        for (const std::string& n : missing) {
            ImGui::PushID(n.c_str());
            ImGui::TextColored({1.0f, 0.65f, 0.25f, 1}, "%s is not a bone of this character", n.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Remove"))
                apply_base([&](Controller& x) { return animation::set_layer_mask(x, layer, n, animation::MaskMode::None); });
            ImGui::PopID();
        }
    }
    ImGui::PopID();
}

} // namespace gamut::editor
