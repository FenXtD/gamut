// SPDX-License-Identifier: Apache-2.0
// Mass and centre of mass in Studio (ADR-1507): what the solver will make of a collider and body,
// shown in the Physics panel and marked in the viewport, without entering Play.
#include "gamut/assets/database.hpp"
#include "gamut/editor/editor.hpp"
#include "gamut/physics/physics.hpp"

#include <cmath>

namespace gamut::editor {

using namespace scene;

std::optional<physics::BodyMassProperties> Editor::body_mass_properties(Entity e) {
    if (play_state_ != PlayState::Editing) {
        if (!play_physics_ || !play_scene_ || !play_scene_->world().alive(e)) return std::nullopt;
        return play_physics_->mass_properties(e);
    }
    Scene& s = active_scene();
    auto& w = s.world();
    if (e.is_null() || !w.alive(e)) return std::nullopt;
    const auto* col = w.get<physics::ColliderComponent>(e);
    if (!col || col->is_trigger) return std::nullopt;
    const auto* rb = w.get<physics::RigidBodyComponent>(e);
    const auto* mr = w.get<MeshRendererComponent>(e);
    const auto* pm = w.get<ProceduralMeshComponent>(e);
    s.update_transforms();
    math::Vec3 pos, scale;
    math::Quat rot;
    math::decompose(s.world_matrix(e), pos, rot, scale);

    MassProbe key;
    key.entity = s.uuid(e);
    key.collider = *col;
    if (rb) key.body = *rb;
    if (mr) {
        key.mesh_asset = mr->mesh_asset;
        key.primitive = mr->primitive;
    }
    key.procedural = pm ? pm->mesh.get() : nullptr;
    key.scale = scale;
    const auto same = [&](const MassProbe& a) {
        const math::Vec3 d = a.scale - key.scale;
        return a.valid && a.entity == key.entity && a.collider == key.collider && a.body == key.body &&
               a.mesh_asset == key.mesh_asset && a.primitive == key.primitive && a.procedural == key.procedural &&
               std::abs(d.x) + std::abs(d.y) + std::abs(d.z) < 1e-6f;
    };
    if (!same(mass_probe_)) {
        // One body at the origin, unrotated, with the entity's scale: the result only depends on
        // the shape and the body, so moving or turning the object reuses it.
        Scene probe;
        const Entity p = probe.create("Probe");
        auto& pw = probe.world();
        pw.get<Transform>(p)->scale = scale;
        pw.add<physics::ColliderComponent>(p) = *col;
        if (rb) pw.add<physics::RigidBodyComponent>(p) = *rb;
        if (mr) pw.add<MeshRendererComponent>(p) = *mr;
        if (pm) pw.add<ProceduralMeshComponent>(p) = *pm;
        probe.update_transforms();
        physics::PhysicsSettings ps;
        ps.async_mesh_triangles = 0;
        if (project_) ps.decomposition_cache = project_->root() / ".gamut" / "cache" / "collision";
        key.local.reset();
        if (auto made = physics::PhysicsWorld::create(ps)) {
            auto world = std::move(made).value();
            if (db_) world->set_mesh_provider(assets::collision_mesh_provider(*db_));
            world->sync(probe, 0.0f);
            key.local = world->mass_properties(p);
        }
        key.valid = true;
        mass_probe_ = std::move(key);
    }
    if (!mass_probe_.local) return std::nullopt;
    physics::BodyMassProperties out = *mass_probe_.local;
    out.local_center_of_mass = mass_probe_.local->center_of_mass; // the probe sits at the origin
    out.center_of_mass = pos + rot.rotate(out.local_center_of_mass);
    out.principal_axes = rot * mass_probe_.local->principal_axes;
    return out;
}

} // namespace gamut::editor
