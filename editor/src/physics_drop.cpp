// SPDX-License-Identifier: Apache-2.0
// Drop with Physics (ADR-1503): settle the selected props onto the level the way Play would, as
// one undo step, without entering Play. The authored scene is never simulated: a copy is, and only
// the resting transforms of the selected roots come back.
#include "gamut/assets/database.hpp"
#include "gamut/editor/editor.hpp"
#include "gamut/editor/undo.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/terrain/terrain.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <format>
#include <string>
#include <unordered_set>
#include <vector>

namespace gamut::editor {

using namespace scene;

namespace {

// The shape the Physics panel's presets would give `e`: the matching analytic primitive, a convex
// hull for a moving model and the exact triangles for a still one. False when `e` shows no mesh.
bool fit_collider(const Scene& s, Entity e, bool moving, physics::ColliderComponent& c) {
    const auto* mr = s.world().get<MeshRendererComponent>(e);
    if (!mr || !mr->visible) return false;
    c = {};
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
    return true;
}

} // namespace

Editor::PhysicsDropResult Editor::drop_with_physics(float max_seconds) {
    PhysicsDropResult out;
    prune_selection();
    if (play_state_ != PlayState::Editing || selection_.empty()) return out;
    Scene& s = active_scene();
    if (runtime::scene_view_mode(s) == runtime::ViewMode::TwoD) {
        notify("Drop with Physics works in 3D scenes", true);
        return out;
    }
    if (pending_dirty_ && !pending_before_.empty()) record_edit("Edit", std::move(pending_before_));
    pending_before_.clear();
    pending_dirty_ = false;
    s.update_transforms();

    // Selected entities without a selected ancestor.
    std::vector<Entity> roots;
    for (const Uuid& u : selection_) {
        const Entity e = s.find(u);
        if (e.is_null()) continue;
        bool nested = false;
        for (Entity p = s.parent(e); !p.is_null() && !nested; p = s.parent(p)) nested = is_selected(p);
        if (!nested && s.world().get<Transform>(e)) roots.push_back(e);
    }
    if (roots.empty()) return out;

    Scene sim;
    if (auto st = sim.load(s.save()); !st.ok()) {
        notify("Drop with Physics: cannot copy the scene: " + st.error().message, true);
        return out;
    }
    sim.update_transforms();
    auto& w = sim.world();

    // Everything under a selected root moves with it and must not collide with it.
    std::unordered_set<std::uint64_t> moving; // entity bits in `sim`
    std::vector<Entity> sim_roots, stack;
    for (const Entity r : roots) {
        const Entity sr = sim.find(s.uuid(r));
        if (sr.is_null()) continue;
        sim_roots.push_back(sr);
        stack.assign(1, sr);
        while (!stack.empty()) {
            const Entity e = stack.back();
            stack.pop_back();
            moving.insert(e.bits());
            for (const Entity c : sim.children(e)) stack.push_back(c);
        }
    }

    // Colliders are fitted only to meshes the drop can reach: those whose world box overlaps the
    // selection's footprint grown by kReach on every side (any height), so a large level does not
    // build triangle shapes for its far side.
    constexpr float kReach = 25.0f;
    math::Aabb reach{{FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
    for (const Entity r : roots) {
        const math::Vec3 p = s.world_matrix(r).transform_point({});
        reach.min = math::min(reach.min, p);
        reach.max = math::max(reach.max, p);
    }
    reach.min = reach.min - math::Vec3{kReach, 0, kReach};
    reach.max = reach.max + math::Vec3{kReach, 0, kReach};
    auto near_drop = [&](Entity orig) {
        bool mesh = false;
        const math::Aabb local = entity_bounds(orig, &mesh);
        if (!mesh) return false;
        const math::Mat4 m = s.world_matrix(orig);
        math::Aabb box{{FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
        for (int i = 0; i < 8; ++i) {
            const math::Vec3 p = m.transform_point({i & 1 ? local.max.x : local.min.x, i & 2 ? local.max.y : local.min.y,
                                                    i & 4 ? local.max.z : local.min.z});
            box.min = math::min(box.min, p);
            box.max = math::max(box.max, p);
        }
        return box.max.x >= reach.min.x && box.min.x <= reach.max.x && box.max.z >= reach.min.z && box.min.z <= reach.max.z;
    };

    // The rest of the world holds still: other bodies freeze, joints and cloth go, and visible
    // meshes without a collider (level art is often authored without one) get a static one so
    // the props land on what the viewport shows. Editor-hidden objects are not there to land on.
    std::vector<Entity> all;
    w.each<Transform>([&](Entity e, const Transform&) { all.push_back(e); });
    for (const Entity e : all) {
        if (w.get<physics::JointComponent>(e)) w.remove<physics::JointComponent>(e);
        if (w.get<physics::ClothComponent>(e)) w.remove<physics::ClothComponent>(e);
        if (w.get<physics::RagdollComponent>(e)) w.remove<physics::RagdollComponent>(e);
        if (w.get<physics::ConstantForceComponent>(e)) w.remove<physics::ConstantForceComponent>(e);
        // Characters and vehicles only move under scripts or input, which do not run here; their
        // bodies stay as static obstacles.
        if (w.get<physics::CharacterControllerComponent>(e)) w.remove<physics::CharacterControllerComponent>(e);
        if (w.get<physics::VehicleComponent>(e)) w.remove<physics::VehicleComponent>(e);
        if (w.get<physics::VehicleWheelComponent>(e)) w.remove<physics::VehicleWheelComponent>(e);
        if (w.get<physics::DestructibleComponent>(e)) w.remove<physics::DestructibleComponent>(e);
        if (moving.contains(e.bits())) continue;
        const Entity orig = s.find(sim.uuid(e));
        if (!orig.is_null() && is_editor_hidden(orig)) {
            if (w.get<physics::ColliderComponent>(e)) w.remove<physics::ColliderComponent>(e);
            if (w.get<physics::RigidBodyComponent>(e)) w.remove<physics::RigidBodyComponent>(e);
            continue;
        }
        if (auto* rb = w.get<physics::RigidBodyComponent>(e)) rb->type = physics::BodyType::Static;
        if (!w.get<physics::ColliderComponent>(e) && !orig.is_null() && near_drop(orig)) {
            physics::ColliderComponent c;
            if (fit_collider(sim, e, false, c)) w.add<physics::ColliderComponent>(e) = c;
        }
    }

    // Each selected root is one dynamic body: its own collider (concave triangles become convex
    // pieces), else one fitted to its mesh, else a box around its children's meshes.
    for (const Entity sr : sim_roots) {
        stack = sim.children(sr);
        while (!stack.empty()) {
            const Entity e = stack.back();
            stack.pop_back();
            if (w.get<physics::ColliderComponent>(e)) w.remove<physics::ColliderComponent>(e);
            if (w.get<physics::RigidBodyComponent>(e)) w.remove<physics::RigidBodyComponent>(e);
            for (const Entity c : sim.children(e)) stack.push_back(c);
        }
        if (auto* own = w.get<physics::ColliderComponent>(sr)) {
            own->is_trigger = false;
            if (own->shape == physics::ColliderComponent::Shape::Mesh) {
                own->shape = physics::ColliderComponent::Shape::Convex;
                own->decompose = true;
            }
        } else if (physics::ColliderComponent fitted; fit_collider(sim, sr, true, fitted)) {
            w.add<physics::ColliderComponent>(sr) = fitted;
        } else {
            // A group: the bounds of its visible meshes in the root's own space.
            const Entity orig = s.find(sim.uuid(sr));
            const math::Mat4 to_root = math::inverse(s.world_matrix(orig));
            math::Aabb box{{FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
            bool any = false;
            stack.assign(1, orig);
            while (!stack.empty()) {
                const Entity e = stack.back();
                stack.pop_back();
                for (const Entity c : s.children(e)) stack.push_back(c);
                bool mesh = false;
                const math::Aabb local = entity_bounds(e, &mesh);
                if (!mesh) continue;
                any = true;
                const math::Mat4 m = to_root * s.world_matrix(e);
                for (int i = 0; i < 8; ++i) {
                    const math::Vec3 p = m.transform_point({i & 1 ? local.max.x : local.min.x, i & 2 ? local.max.y : local.min.y,
                                                            i & 4 ? local.max.z : local.min.z});
                    box.min = math::min(box.min, p);
                    box.max = math::max(box.max, p);
                }
            }
            physics::ColliderComponent c;
            if (any) {
                c.size = math::max(box.max - box.min, math::Vec3{0.01f, 0.01f, 0.01f});
                c.offset = (box.min + box.max) * 0.5f;
            } else {
                c.size = {0.2f, 0.2f, 0.2f}; // an empty: a small pebble
            }
            w.add<physics::ColliderComponent>(sr) = c;
        }
        auto* rb = w.get<physics::RigidBodyComponent>(sr);
        if (!rb) rb = &w.add<physics::RigidBodyComponent>(sr);
        rb->type = physics::BodyType::Dynamic;
        if (!(rb->mass > 0.0f)) rb->mass = 1.0f;
        rb->start_awake = true;
        rb->linear_velocity = {};
        rb->angular_velocity = {};
    }

    // Terrain collides through the heightfields its system attaches.
    if (db_) {
        terrain::TerrainSystem terrains(assets::terrain_provider(*db_));
        terrains.update(sim);
    }

    physics::PhysicsSettings ps;
    ps.jobs = &workers();
    ps.async_mesh_triangles = 0; // build every shape now: the drop must see all of them
    if (project_) {
        std::copy(project_->settings().physics_layer_matrix.begin(), project_->settings().physics_layer_matrix.end(), ps.layer_matrix);
        ps.decomposition_cache = project_->root() / ".gamut" / "cache" / "collision";
    }
    auto created = physics::PhysicsWorld::create(ps);
    if (!created) {
        notify("Drop with Physics: " + created.error().message, true);
        return out;
    }
    auto pw = std::move(created).value();
    if (db_) pw->set_mesh_provider(assets::collision_mesh_provider(*db_));

    // The lowest point of the still world: a root below it fell off the edge.
    float floor_y = FLT_MAX;
    w.each<WorldTransform>([&](Entity e, const WorldTransform& wt) {
        if (!moving.contains(e.bits())) floor_y = std::min(floor_y, wt.matrix.transform_point({}).y);
    });
    if (floor_y == FLT_MAX) floor_y = 0.0f;
    floor_y -= 50.0f;

    constexpr float kDt = 1.0f / 60.0f;
    const int max_steps = std::clamp(static_cast<int>(std::ceil(max_seconds / kDt)), 1, 60 * 120);
    int quiet = 0;
    for (int i = 0; i < max_steps; ++i) {
        pw->step(sim, kDt);
        out.seconds += kDt;
        // Only the selection is dynamic, so nothing active means it has come to rest.
        quiet = pw->stats().active_3d == 0 && i > 2 ? quiet + 1 : 0;
        if (quiet >= 3) {
            out.settled = true;
            break;
        }
    }
    sim.update_transforms();

    std::vector<Uuid> ids;
    for (const Entity r : roots) ids.push_back(s.uuid(r));
    auto before = capture(s, ids);
    for (const Entity r : roots) {
        const Entity sr = sim.find(s.uuid(r));
        if (sr.is_null()) continue;
        const math::Mat4 world = sim.world_matrix(sr);
        const math::Vec3 at = world.transform_point({});
        if (!std::isfinite(at.x) || !std::isfinite(at.y) || !std::isfinite(at.z) || at.y < floor_y) {
            ++out.fell_off;
            continue;
        }
        Transform* t = s.world().get<Transform>(r);
        if (!t) continue;
        const Entity p = s.parent(r);
        const math::Mat4 parent_world = p.is_null() ? math::Mat4{} : s.world_matrix(p);
        const math::Vec3 scale = t->scale; // physics never scales: keep the authored value exactly
        math::decompose(math::inverse(parent_world) * world, t->position, t->rotation, t->scale);
        t->scale = scale;
        s.update_transforms();
        ++out.moved;
    }
    if (out.moved > 0)
        record_edit(out.moved == 1 ? "Drop with physics" : std::format("Drop with physics ({})", out.moved), std::move(before));
    std::string msg = out.moved == 0 ? std::string("Nothing to land on below the selection")
                                     : std::format("Dropped {} object{} ({:.1f} s{})", out.moved, out.moved == 1 ? "" : "s",
                                                   out.seconds, out.settled ? "" : ", still moving");
    if (out.fell_off > 0) msg += std::format("; {} fell off the world and stayed put", out.fell_off);
    notify(msg, out.moved == 0);
    return out;
}

} // namespace gamut::editor
