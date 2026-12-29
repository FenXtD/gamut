// SPDX-License-Identifier: Apache-2.0
// Physics panel (ADR-0571): what collides and falls in the scene, in one place. Counts of 3D and
// 2D bodies, colliders, triggers, joints, characters, vehicles and cloth; one-click physics for
// the selection (a collider fitted to its mesh plus the right body); the live solver numbers
// during Play; every moving body; and plain-language problems for objects that will not behave.
#include "gamut/editor/editor.hpp"
#include "widgets.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <vector>

namespace gamut::editor {

namespace tk = ui::tokens;
using namespace scene;

namespace {

std::string label_of(const Scene& s, Entity e) {
    const auto* n = s.world().get<Name>(e);
    return n ? n->value : std::string("Object");
}

bool non_uniform(math::Vec3 v) {
    const float a = std::abs(v.x), b = std::abs(v.y), c = std::abs(v.z);
    const float hi = std::max({a, b, c}), lo = std::min({a, b, c});
    return hi > 0.0f && (hi - lo) / hi > 0.01f;
}

// A collider that fits the object's own mesh: primitives get the matching analytic shape, models
// a convex hull when they move and the exact triangles when they do not.
physics::ColliderComponent fitted_collider(const Scene& s, Entity e, bool moving) {
    physics::ColliderComponent c;
    const auto* mr = s.world().get<MeshRendererComponent>(e);
    if (!mr) return c; // a unit box
    if (!mr->mesh_asset.is_nil()) {
        c.shape = moving ? physics::ColliderComponent::Shape::Convex : physics::ColliderComponent::Shape::Mesh;
    } else if (mr->primitive == "sphere") {
        c.shape = physics::ColliderComponent::Shape::Sphere;
        c.radius = 0.5f;
    } else if (mr->primitive == "cylinder") {
        c.shape = physics::ColliderComponent::Shape::Cylinder;
        c.radius = 0.5f;
        c.height = 1.0f;
    } else if (mr->primitive == "plane") {
        c.size = {1.0f, 0.02f, 1.0f};
        c.offset = {0, -0.01f, 0};
    }
    return c;
}

} // namespace

const char* Editor::physics_preset_name(PhysicsPreset p) noexcept {
    switch (p) {
    case Editor::PhysicsPreset::Solid: return "Solid";
    case Editor::PhysicsPreset::Prop: return "Falling prop";
    case Editor::PhysicsPreset::Trigger: return "Trigger zone";
    case Editor::PhysicsPreset::Platform: return "Moving platform";
    }
    return "Solid";
}

bool Editor::make_physical(Entity e, PhysicsPreset preset) {
    Scene& s = active_scene();
    auto& w = s.world();
    if (!w.alive(e)) return false;
    auto before = capture(s, {s.uuid(e)});
    const bool moving = preset == PhysicsPreset::Prop || preset == PhysicsPreset::Platform;
    physics::ColliderComponent c = fitted_collider(s, e, moving);
    if (const auto* old = w.get<physics::ColliderComponent>(e)) {
        // Keep a collider the user already shaped; only fix what the preset needs.
        const bool mesh_on_mover = moving && old->shape == physics::ColliderComponent::Shape::Mesh;
        const auto shape = c.shape;
        c = *old;
        if (mesh_on_mover) {
            // A moving body cannot use triangles: keep the concave shape as convex pieces (ADR-0705).
            c.shape = shape == physics::ColliderComponent::Shape::Mesh ? physics::ColliderComponent::Shape::Convex : shape;
            c.decompose = c.shape == physics::ColliderComponent::Shape::Convex;
        }
    }
    c.is_trigger = preset == PhysicsPreset::Trigger;
    if (c.is_trigger && c.shape == physics::ColliderComponent::Shape::Mesh) c.shape = physics::ColliderComponent::Shape::Convex;
    if (auto* cur = w.get<physics::ColliderComponent>(e)) *cur = c;
    else w.add<physics::ColliderComponent>(e) = c;
    switch (preset) {
    case PhysicsPreset::Solid:
    case PhysicsPreset::Trigger:
        if (w.get<physics::RigidBodyComponent>(e)) w.remove<physics::RigidBodyComponent>(e);
        break;
    case PhysicsPreset::Prop: {
        auto* rb = w.get<physics::RigidBodyComponent>(e);
        if (!rb) rb = &w.add<physics::RigidBodyComponent>(e);
        rb->type = physics::BodyType::Dynamic;
        if (!(rb->mass > 0.0f)) rb->mass = 1.0f;
        break;
    }
    case PhysicsPreset::Platform: {
        auto* rb = w.get<physics::RigidBodyComponent>(e);
        if (!rb) rb = &w.add<physics::RigidBodyComponent>(e);
        rb->type = physics::BodyType::Kinematic;
        break;
    }
    }
    if (play_state_ == PlayState::Editing) record_edit(std::format("Make Physical: {}", physics_preset_name(preset)), std::move(before));
    return true;
}

Editor::PhysicsReport Editor::physics_report() {
    PhysicsReport r;
    Scene& s = active_scene();
    auto& w = s.world();
    const auto problem = [&](Entity e, std::string text) { r.problems.push_back({s.uuid(e), std::move(text)}); };
    w.each<physics::ColliderComponent>([&](Entity e, const physics::ColliderComponent& c) {
        const auto* rb = w.get<physics::RigidBodyComponent>(e);
        if (c.is_trigger) ++r.triggers;
        else if (!rb) ++r.static_colliders;
        const bool uses_mesh = c.shape == physics::ColliderComponent::Shape::Mesh || c.shape == physics::ColliderComponent::Shape::Convex;
        if (uses_mesh && c.mesh_asset.is_nil() && !w.get<MeshRendererComponent>(e) && !w.get<ProceduralMesh>(e))
            problem(e, std::format("\"{}\" has a {} collider but no mesh to build it from, so it does not collide.", label_of(s, e),
                                   c.shape == physics::ColliderComponent::Shape::Mesh ? "mesh" : "convex"));
        if (rb && rb->type == physics::BodyType::Dynamic && c.shape == physics::ColliderComponent::Shape::Mesh)
            problem(e, std::format("\"{}\" falls with a mesh collider, which moving bodies replace with its convex decomposition. Use "
                                   "Convex with Decompose (or a box) to see the real shape.",
                                   label_of(s, e)));
        const bool round = c.shape == physics::ColliderComponent::Shape::Sphere || c.shape == physics::ColliderComponent::Shape::Capsule ||
                           c.shape == physics::ColliderComponent::Shape::Cylinder;
        if (round)
            if (const auto* t = w.get<Transform>(e); t && non_uniform(t->scale))
                problem(e, std::format("\"{}\" is stretched (scale {:.2g} x {:.2g} x {:.2g}) but its {} collider stays round. Use a box "
                                       "or convex collider, or scale it evenly.",
                                       label_of(s, e), t->scale.x, t->scale.y, t->scale.z,
                                       c.shape == physics::ColliderComponent::Shape::Sphere    ? "sphere"
                                       : c.shape == physics::ColliderComponent::Shape::Capsule ? "capsule"
                                                                                               : "cylinder"));
    });
    w.each<physics::RigidBodyComponent>([&](Entity e, const physics::RigidBodyComponent& rb) {
        switch (rb.type) {
        case physics::BodyType::Dynamic: ++r.dynamic; break;
        case physics::BodyType::Kinematic: ++r.kinematic; break;
        case physics::BodyType::Static: ++r.static_bodies; break;
        }
        if (rb.type != physics::BodyType::Static)
            r.bodies.push_back({s.uuid(e), label_of(s, e), rb.type, rb.mass, false});
        if (!w.get<physics::ColliderComponent>(e) && !w.get<physics::CharacterControllerComponent>(e))
            problem(e, std::format("\"{}\" has a Rigidbody but no Collider on the same object, so physics ignores it. Add a "
                                   "Collider (Make Physical does both).",
                                   label_of(s, e)));
        if (rb.type == physics::BodyType::Dynamic && !(rb.mass > 0.0f && std::isfinite(rb.mass)))
            problem(e, std::format("\"{}\" has no mass ({}); give it a positive mass in kilograms.", label_of(s, e), rb.mass));
        if (w.get<physics::RigidBody2DComponent>(e))
            problem(e, std::format("\"{}\" has both a 3D and a 2D Rigidbody; keep the one that matches the game.", label_of(s, e)));
    });
    w.each<physics::JointComponent>([&](Entity e, const physics::JointComponent& j) {
        ++r.joints;
        if (!w.get<physics::RigidBodyComponent>(e))
            problem(e, std::format("\"{}\" has a Joint but no Rigidbody, so there is nothing to connect.", label_of(s, e)));
        if (!j.connected.is_nil()) {
            const Entity other = s.find(j.connected);
            if (other.is_null())
                problem(e, std::format("\"{}\"'s Joint connects to an object that no longer exists; it will hold to the world instead.",
                                       label_of(s, e)));
            else if (!w.get<physics::RigidBodyComponent>(other))
                problem(e, std::format("\"{}\"'s Joint connects to \"{}\", which has no Rigidbody.", label_of(s, e), label_of(s, other)));
        }
    });
    w.each<physics::CharacterControllerComponent>([&](Entity, const physics::CharacterControllerComponent&) { ++r.characters; });
    w.each<physics::VehicleComponent>([&](Entity e, const physics::VehicleComponent&) {
        ++r.vehicles;
        const auto* rb = w.get<physics::RigidBodyComponent>(e);
        if (!rb || rb->type != physics::BodyType::Dynamic || !w.get<physics::ColliderComponent>(e))
            problem(e, std::format("\"{}\" is a Vehicle but needs a dynamic Rigidbody and a Collider for its chassis.", label_of(s, e)));
    });
    w.each<physics::ClothComponent>([&](Entity, const physics::ClothComponent&) { ++r.cloths; });
    w.each<physics::RigidBody2DComponent>([&](Entity e, const physics::RigidBody2DComponent& rb) {
        ++r.bodies_2d;
        if (rb.type != physics::BodyType::Static) r.bodies.push_back({s.uuid(e), label_of(s, e), rb.type, rb.mass, true});
        if (!w.get<physics::Collider2DComponent>(e) && !w.get<physics::CharacterController2DComponent>(e))
            problem(e, std::format("\"{}\" has a 2D Rigidbody but no 2D Collider, so it does not collide.", label_of(s, e)));
    });
    w.each<physics::Collider2DComponent>([&](Entity, const physics::Collider2DComponent&) { ++r.colliders_2d; });
    w.each<physics::CharacterController2DComponent>([&](Entity, const physics::CharacterController2DComponent&) { ++r.characters_2d; });
    return r;
}

void Editor::draw_physics_panel() {
    if (!show_physics_) return;
    ImGui::SetNextWindowSize(ImVec2(400, 620), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(panel_title(Panel::Physics), &show_physics_)) {
        ImGui::End();
        return;
    }
    Scene& s = active_scene();
    auto& w = s.world();
    const bool playing = play_state_ != PlayState::Editing;
    const PhysicsReport r = physics_report();
    ImGui::PushTextWrapPos(0);

    // --- Selection --------------------------------------------------------------------------
    kit::section_label("Selected object");
    const Entity sel = selected();
    if (sel.is_null() || !w.alive(sel)) {
        ImGui::TextColored(tk::kTextMuted, "Select an object to make it solid, fall, act as a trigger or carry things.");
    } else {
        const auto* c = w.get<physics::ColliderComponent>(sel);
        const auto* rb = w.get<physics::RigidBodyComponent>(sel);
        const char* now = !c && !rb                                         ? "not physical"
                          : !c                                              ? "a body without a collider"
                          : c->is_trigger                                   ? "a trigger zone"
                          : !rb || rb->type == physics::BodyType::Static    ? "solid (does not move)"
                          : rb->type == physics::BodyType::Dynamic          ? "a falling prop"
                                                                            : "a moving platform";
        ImGui::TextColored(tk::kInfo, "\"%s\" is %s", label_of(s, sel).c_str(), now);
        static constexpr PhysicsPreset kPresets[] = {PhysicsPreset::Solid, PhysicsPreset::Prop, PhysicsPreset::Trigger, PhysicsPreset::Platform};
        static constexpr const char* kTips[] = {
            "Walls, floors and level geometry: a collider that never moves",
            "Crates, balls and debris: falls, bounces and can be pushed (dynamic body)",
            "Overlap-only zone for scripts (checkpoints, doors, damage areas); nothing collides with it",
            "Moved by scripts or animation and carries what stands on it (kinematic body)",
        };
        for (int i = 0; i < 4; ++i) {
            if (i % 2) ImGui::SameLine();
            const float wdt = i % 2 ? ImGui::GetContentRegionAvail().x : ImGui::GetContentRegionAvail().x * 0.5f - 4.0f;
            if (ImGui::Button(physics_preset_name(kPresets[i]), ImVec2(wdt, 0))) (void)make_physical(sel, kPresets[i]);
            kit::tooltip(kTips[i]);
        }
        ImGui::TextColored(tk::kTextMuted, "The collider fits the object's mesh; fine-tune it in the Inspector.");
        // What the solver makes of it (ADR-1507): mass, centre of mass and how hard it is to spin.
        if (const auto m = body_mass_properties(sel); m && m->dynamic) {
            kit::begin_props();
            const auto prow = [](const char* k, const std::string& v, const char* tip) {
                ImGui::AlignTextToFramePadding();
                (void)kit::prop(k);
                ImGui::TextUnformatted(v.c_str());
                kit::tooltip(tip);
            };
            prow("Mass", std::format("{:.3g} kg", m->mass), "RigidBody mass, spread evenly over the collider's volume");
            const math::Vec3 com = m->local_center_of_mass;
            prow("Centre of mass", std::format("{:.3f}, {:.3f}, {:.3f} m", com.x, com.y, com.z),
                 "From the object's origin in its own axes; marked in the viewport while selected. Move it with the collider's offset");
            prow("Inertia", std::format("{:.3g}, {:.3g}, {:.3g} kg m^2", m->inertia.x, m->inertia.y, m->inertia.z),
                 "Resistance to spinning about the three principal axes (drawn at the centre of mass)");
            kit::end_props();
        }
        ImGui::BeginDisabled(playing);
        if (ImGui::Button("Drop with Physics", ImVec2(-1, 0))) (void)drop_with_physics();
        ImGui::EndDisabled();
        kit::tooltip("Simulate the selection falling onto the level and keep where it comes to rest (one undo step). "
                     "Meshes without colliders count as solid; nothing else moves.");
    }

    // --- Scene summary ------------------------------------------------------------------------
    ImGui::Spacing();
    kit::section_label("In this scene");
    kit::begin_props();
    const auto row = [](const char* k, const std::string& v) {
        ImGui::AlignTextToFramePadding();
        (void)kit::prop(k);
        ImGui::TextUnformatted(v.c_str());
    };
    row("Moving bodies", std::format("{} falling, {} scripted", r.dynamic, r.kinematic));
    row("Solid colliders", std::format("{}", r.static_colliders + r.static_bodies));
    row("Triggers", std::format("{}", r.triggers));
    row("Joints", std::format("{}", r.joints));
    row("Characters", std::format("{}", r.characters));
    if (r.vehicles) row("Vehicles", std::format("{}", r.vehicles));
    if (r.cloths) row("Cloth", std::format("{}", r.cloths));
    if (r.bodies_2d || r.colliders_2d || r.characters_2d)
        row("2D", std::format("{} bodies, {} colliders, {} characters", r.bodies_2d, r.colliders_2d, r.characters_2d));
    kit::end_props();
    ImGui::Checkbox("Show all colliders in viewport", &show_colliders_);
    kit::tooltip("Draws every collider's shape over the scene. Selected objects always show theirs.");
    ImGui::SameLine();
    if (ImGui::SmallButton("Collision layers...")) show_panel(Panel::ProjectSettings);
    kit::tooltip("Name layers and choose which layers touch in Project Settings > Physics");

    // --- Live ---------------------------------------------------------------------------------
    if (playing && play_physics_) {
        ImGui::Spacing();
        kit::section_label("Running now");
        const physics::PhysicsStats st = play_physics_->stats();
        kit::begin_props();
        row("Awake bodies", std::format("{} of {} (3D), {} of {} (2D)", st.active_3d, st.bodies_3d, st.awake_2d, st.bodies_2d));
        row("Contacts", std::format("{}", st.contacts_last_step));
        row("Last step", std::format("{:.2f} ms", st.last_step_ms));
        if (st.mesh_shapes_pending) row("Shapes building", std::format("{}", st.mesh_shapes_pending));
        if (st.cloths) row("Cloth particles", std::format("{}", st.cloth_particles));
        kit::end_props();
    }

    // --- Moving bodies --------------------------------------------------------------------------
    if (!r.bodies.empty()) {
        ImGui::Spacing();
        kit::section_label("Moving bodies");
        if (ImGui::BeginTable("phys_bodies", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY,
                              ImVec2(0, std::min(220.0f, ImGui::GetTextLineHeightWithSpacing() * static_cast<float>(r.bodies.size() + 1) + 8)))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Object");
            ImGui::TableSetupColumn("Kind");
            ImGui::TableSetupColumn("Mass");
            ImGui::TableHeadersRow();
            ImGuiListClipper clip;
            clip.Begin(static_cast<int>(r.bodies.size()));
            while (clip.Step())
                for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                    const auto& b = r.bodies[static_cast<std::size_t>(i)];
                    const Entity e = s.find(b.id);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::PushID(i);
                    if (ImGui::Selectable(b.name.c_str(), e == sel) && !e.is_null()) select(e);
                    ImGui::PopID();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(std::format("{}{}", b.type == physics::BodyType::Dynamic ? "falling" : "scripted",
                                                       b.two_d ? " (2D)" : "")
                                               .c_str());
                    ImGui::TableNextColumn();
                    if (b.type == physics::BodyType::Dynamic) ImGui::Text("%.1f kg", b.mass);
                    else ImGui::TextDisabled("-");
                }
            ImGui::EndTable();
        }
    }

    // --- Problems ------------------------------------------------------------------------------
    ImGui::Spacing();
    kit::section_label("Problems");
    if (r.problems.empty()) ImGui::TextColored(tk::kSuccess, "No physics problems found.");
    for (std::size_t i = 0; i < r.problems.size(); ++i) {
        const auto& p = r.problems[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::TextColored(tk::kWarning, "%s", p.text.c_str());
        if (const Entity e = s.find(p.id); !e.is_null()) {
            if (ImGui::SmallButton("Select")) select(e);
        }
        ImGui::PopID();
    }
    ImGui::PopTextWrapPos();
    ImGui::End();
}

} // namespace gamut::editor
