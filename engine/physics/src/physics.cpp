// SPDX-License-Identifier: Apache-2.0
#include "gamut/physics/physics.hpp"

#include "internal.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/gameplay/capture.hpp"
#include "gamut/gameplay/queries.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <unordered_set>

namespace gamut::physics {

namespace detail {

detail::Pose world_pose(const scene::Scene& scene, Entity e) {
    return world_pose(scene, e, scene.world().get<scene::Hierarchy>(e), scene.world().get<scene::Transform>(e));
}

detail::Pose world_pose(const scene::Scene& scene, Entity e, const scene::Hierarchy* hierarchy, const scene::Transform* t) {
    Pose p;
    // A root with a positive scale and a unit rotation is its own world pose: skip building the
    // matrix and decomposing it back (most bodies; sync reads every collider each step).
    if (!hierarchy || hierarchy->parent.is_null()) {
        if (!t) return p;
        const math::Quat& q = t->rotation;
        const float qq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        if (t->scale.x > 0 && t->scale.y > 0 && t->scale.z > 0 && std::fabs(qq - 1.0f) < 1e-4f) {
            p.position = t->position;
            p.rotation = math::normalize(t->rotation);
            p.scale = t->scale;
            return p;
        }
    }
    math::decompose(scene.world_matrix(e), p.position, p.rotation, p.scale);
    p.rotation = math::normalize(p.rotation);
    return p;
}

void write_world_pose(scene::Scene& scene, Entity e, math::Vec3 position, math::Quat rotation) {
    auto* t = scene.world().get<scene::Transform>(e);
    if (!t) return;
    const Entity parent = scene.parent(e);
    if (parent.is_null() || !scene.world().alive(parent)) {
        t->position = position;
        t->rotation = math::normalize(rotation);
        return;
    }
    const math::Vec3 scale = t->scale;
    const math::Mat4 local = math::inverse(scene.world_matrix(parent)) * math::Mat4::trs(position, rotation, {1, 1, 1});
    math::Vec3 lp, ls;
    math::Quat lq;
    math::decompose(local, lp, lq, ls);
    t->position = lp;
    t->rotation = math::normalize(lq);
    t->scale = scale;
}

void sort_events(std::vector<ContactEvent>& events) {
    for (auto& ev : events)
        if (ev.b.bits() < ev.a.bits()) {
            std::swap(ev.a, ev.b);
            ev.normal = ev.normal * -1.0f;
        }
    std::stable_sort(events.begin(), events.end(), [](const ContactEvent& x, const ContactEvent& y) {
        if (x.kind != y.kind) return x.kind > y.kind; // End before Begin: re-entry stays consistent
        if (x.a.bits() != y.a.bits()) return x.a.bits() < y.a.bits();
        return x.b.bits() < y.b.bits();
    });
}

} // namespace detail

// ---- collision meshes ----------------------------------------------------------------------

Result<std::shared_ptr<const CollisionMesh>> make_collision_mesh(std::vector<math::Vec3> positions,
                                                                 std::vector<std::uint32_t> indices) {
    if (indices.size() % 3 != 0) return Error{ErrorCode::InvalidArgument, "collision mesh: index count is not a multiple of 3"};
    for (const std::uint32_t i : indices)
        if (i >= positions.size()) return Error{ErrorCode::InvalidArgument, "collision mesh: index out of range"};
    auto mesh = std::make_shared<CollisionMesh>();
    for (const math::Vec3& p : positions) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
            return Error{ErrorCode::InvalidArgument, "collision mesh: non-finite vertex position"};
        mesh->bounds.expand(p);
    }
    mesh->positions = std::move(positions);
    mesh->indices = std::move(indices);
    return std::shared_ptr<const CollisionMesh>(std::move(mesh));
}

namespace {
std::string source_key(const CollisionMeshSource& s) {
    std::string key(sizeof(std::uint64_t) * 2 + sizeof(std::uint32_t), '\0');
    std::memcpy(key.data(), &s.model.hi, sizeof(std::uint64_t));
    std::memcpy(key.data() + 8, &s.model.lo, sizeof(std::uint64_t));
    std::memcpy(key.data() + 16, &s.mesh_index, sizeof(std::uint32_t));
    key += s.primitive;
    return key;
}
} // namespace

void CollisionMeshCache::set_provider(CollisionMeshProvider provider) {
    provider_ = std::move(provider);
    models_.clear();
}

std::shared_ptr<const CollisionMesh> CollisionMeshCache::load(const CollisionMeshSource& source) {
    if (source.model.is_nil() && source.primitive.empty()) return nullptr;
    std::string key = source_key(source);
    if (const auto it = models_.find(key); it != models_.end()) return it->second;
    std::shared_ptr<const CollisionMesh> mesh = provider_ ? provider_(source) : nullptr;
    if (!provider_) return nullptr; // nothing cached: a provider set later may still load it
    models_.emplace(std::move(key), mesh);
    return mesh;
}

std::shared_ptr<const CollisionMesh> CollisionMeshCache::resolve(scene::Scene& scene, Entity e, const ColliderComponent& col) {
    ecs::World& w = scene.world();
    if (!col.mesh_asset.is_nil()) return load({col.mesh_asset, col.mesh_index, {}});
    if (const auto* pm = w.get<scene::ProceduralMeshComponent>(e); pm && pm->mesh) {
        auto& slot = procedural_[pm->mesh->id];
        if (!slot.mesh || slot.source.expired()) {
            auto made = make_collision_mesh(pm->mesh->positions, pm->mesh->indices);
            slot.source = pm->mesh;
            slot.mesh = made ? *made : nullptr;
        }
        // Forget meshes whose procedural source is gone (scripts rebuilding geometry every frame).
        if (procedural_.size() > 256)
            std::erase_if(procedural_, [](const auto& kv) { return kv.second.source.expired(); });
        return slot.mesh;
    }
    if (const auto* mr = w.get<scene::MeshRendererComponent>(e)) {
        if (!mr->mesh_asset.is_nil()) return load({mr->mesh_asset, mr->mesh_index, {}});
        if (!mr->primitive.empty()) return load({Uuid{}, 0, mr->primitive});
    }
    return nullptr;
}

void CollisionMeshCache::invalidate(const Uuid& model) {
    std::erase_if(models_, [&](const auto& kv) {
        Uuid u;
        std::memcpy(&u.hi, kv.first.data(), sizeof(std::uint64_t));
        std::memcpy(&u.lo, kv.first.data() + 8, sizeof(std::uint64_t));
        return u == model;
    });
}

void CollisionMeshCache::invalidate() {
    models_.clear();
    procedural_.clear();
    edges_.clear();
}

std::vector<std::uint32_t> unique_edges(std::span<const std::uint32_t> indices, std::size_t max_triangles) {
    const std::size_t n = std::min(indices.size() / 3, max_triangles);
    std::vector<std::uint32_t> out;
    out.reserve(n * 3); // about 1.5 pairs a triangle on closed meshes, 3 on triangle soups
    std::unordered_set<std::uint64_t> seen;
    seen.reserve(n * 2);
    for (std::size_t t = 0; t < n; ++t)
        for (int k = 0; k < 3; ++k) {
            const std::uint32_t a = indices[t * 3 + static_cast<std::size_t>(k)], b = indices[t * 3 + static_cast<std::size_t>((k + 1) % 3)];
            if (a == b) continue;
            const std::uint64_t key = (static_cast<std::uint64_t>(std::min(a, b)) << 32) | std::max(a, b);
            if (!seen.insert(key).second) continue;
            out.push_back(a);
            out.push_back(b);
        }
    return out;
}

const std::vector<std::uint32_t>& CollisionMeshCache::wire_edges(const std::shared_ptr<const CollisionMesh>& mesh, std::size_t max_triangles) {
    static const std::vector<std::uint32_t> kNone;
    if (!mesh) return kNone;
    // Drop entries of meshes that are gone (their address may be reused).
    if (edges_.size() > 64) std::erase_if(edges_, [](const auto& kv) { return kv.second.mesh.expired(); });
    Edges& e = edges_[mesh.get()];
    if (e.mesh.lock() != mesh || e.max_triangles != max_triangles) {
        e.mesh = mesh;
        e.max_triangles = max_triangles;
        e.pairs = unique_edges(mesh->indices, max_triangles);
    }
    return e.pairs;
}

struct PhysicsWorld::Impl {
    CollisionMeshCache meshes; // before w3, which keeps a pointer to it
    PhysicsSettings settings;
    std::unique_ptr<detail::World3D> w3;
    std::unique_ptr<detail::World2D> w2;
    std::vector<ContactEvent> events;
    std::vector<ContactEvent> scratch;
    detail::DestructionState destruction;
};

PhysicsWorld::PhysicsWorld(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
PhysicsWorld::~PhysicsWorld() = default;

std::uint32_t PhysicsWorld::layer_query_mask(int layer) const noexcept {
    if (layer < 0 || layer >= kMaxLayers) return kAllLayers;
    return impl_->settings.layer_matrix[layer];
}

Result<std::unique_ptr<PhysicsWorld>> PhysicsWorld::create(const PhysicsSettings& settings) {
    if (settings.max_bodies == 0 || settings.max_bodies > (1u << 23))
        return Error{ErrorCode::InvalidArgument, "physics: max_bodies must be in [1, 2^23]"};
    register_components();
    auto impl = std::make_unique<Impl>();
    impl->settings = settings;
    impl->w3 = detail::World3D::create(settings, &impl->meshes);
    impl->w2 = detail::World2D::create(settings);
    impl->destruction.decomposition_cache = settings.decomposition_cache;
    return std::unique_ptr<PhysicsWorld>(new PhysicsWorld(std::move(impl)));
}

void PhysicsWorld::sync(scene::Scene& scene, float dt) {
    impl_->w3->sync(scene, dt);
    impl_->w2->sync(scene, dt);
}

std::size_t apply_constant_forces(scene::Scene& scene, PhysicsWorld& world) {
    std::size_t pushed = 0;
    const auto finite = [](const math::Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    const auto zero = [](const math::Vec3& v) { return v.x == 0.0f && v.y == 0.0f && v.z == 0.0f; };
    scene.world().each<ConstantForceComponent>([&](Entity e, ConstantForceComponent& c) {
        if (!c.enabled || !world.has_body(e)) return;
        const auto* rb = scene.world().get<RigidBodyComponent>(e);
        const auto* rb2 = scene.world().get<RigidBody2DComponent>(e);
        if ((rb && rb->type != BodyType::Dynamic) || (rb2 && rb2->type != BodyType::Dynamic)) return;
        math::Vec3 f = c.force, t = c.torque;
        if (!zero(c.relative_force) || !zero(c.relative_torque)) {
            const math::Mat4 m = scene.world_matrix(e);
            // Rotation only: the columns' directions, normalized so scale does not change the push.
            const auto axis = [&](int col) { return math::normalize(math::Vec3{m.c[col].x, m.c[col].y, m.c[col].z}); };
            const math::Vec3 ax = axis(0), ay = axis(1), az = axis(2);
            f = f + ax * c.relative_force.x + ay * c.relative_force.y + az * c.relative_force.z;
            t = t + ax * c.relative_torque.x + ay * c.relative_torque.y + az * c.relative_torque.z;
        }
        if (c.acceleration) {
            const float mass = rb ? rb->mass : (rb2 ? rb2->mass : 1.0f);
            f = f * mass;
            t = t * mass; // an approximation: scales by mass, not by the inertia tensor
        }
        if (!finite(f) || !finite(t)) return;
        if (!zero(f)) world.add_force(e, f);
        if (!zero(t)) world.add_torque(e, t);
        ++pushed;
    });
    return pushed;
}

void PhysicsWorld::step(scene::Scene& scene, float dt) {
    GAMUT_PROFILE_SCOPE("physics.step");
    (void)apply_constant_forces(scene, *this);
    impl_->scratch.clear();
    detail::restore_fragments(scene, impl_->destruction, impl_->meshes);
    impl_->w3->step(scene, dt, impl_->scratch);
    const std::size_t n3 = impl_->scratch.size();
    impl_->w2->step(scene, dt, impl_->scratch);
    for (std::size_t i = n3; i < impl_->scratch.size(); ++i) impl_->scratch[i].is_2d = true;
    detail::sort_events(impl_->scratch);
    impl_->events.insert(impl_->events.end(), impl_->scratch.begin(), impl_->scratch.end());
    detail::destruction_step(scene, *this, impl_->destruction, impl_->meshes, impl_->scratch, dt);
}

void PhysicsWorld::damage(Entity e, math::Vec3 point, float impulse) {
    impl_->destruction.pending.push_back({e, point, impulse});
}
std::size_t PhysicsWorld::restore_fragments(scene::Scene& scene) {
    return detail::restore_fragments(scene, impl_->destruction, impl_->meshes);
}

void PhysicsWorld::clear() {
    impl_->w3->clear();
    impl_->w2->clear();
    impl_->events.clear();
    impl_->destruction.pending.clear();
}

void PhysicsWorld::begin_frame() { impl_->events.clear(); }
const std::vector<ContactEvent>& PhysicsWorld::events() const noexcept { return impl_->events; }

std::optional<RaycastHit> PhysicsWorld::raycast(math::Vec3 o, math::Vec3 d, float max, std::uint32_t mask,
                                                Entity ignore) const {
    return impl_->w3->raycast(o, d, max, mask, ignore);
}
std::vector<RaycastHit> PhysicsWorld::raycast_all(math::Vec3 o, math::Vec3 d, float max, std::uint32_t mask,
                                                  std::size_t max_hits) const {
    return impl_->w3->raycast_all(o, d, max, mask, max_hits);
}
std::vector<Entity> PhysicsWorld::overlap_sphere(math::Vec3 c, float r, std::uint32_t mask) const {
    return impl_->w3->overlap_sphere(c, r, mask);
}
std::vector<Entity> PhysicsWorld::overlap_box(math::Vec3 c, math::Vec3 h, math::Quat q, std::uint32_t mask) const {
    return impl_->w3->overlap_box(c, h, q, mask);
}
std::optional<RaycastHit> PhysicsWorld::raycast_2d(math::Vec2 o, math::Vec2 d, float max, std::uint32_t mask,
                                                   Entity ignore) const {
    return impl_->w2->raycast(o, d, max, mask, ignore);
}
std::vector<RaycastHit> PhysicsWorld::raycast_all_2d(math::Vec2 o, math::Vec2 d, float max, std::uint32_t mask,
                                                     std::size_t max_hits) const {
    return impl_->w2->raycast_all(o, d, max, mask, max_hits);
}
std::vector<Entity> PhysicsWorld::overlap_circle_2d(math::Vec2 c, float r, std::uint32_t mask) const {
    return impl_->w2->overlap_circle(c, r, mask);
}
std::vector<Entity> PhysicsWorld::overlap_box_2d(math::Vec2 c, math::Vec2 h, float angle, std::uint32_t mask) const {
    return impl_->w2->overlap_box(c, h, angle, mask);
}

bool PhysicsWorld::has_body(Entity e) const { return impl_->w3->has_body(e) || impl_->w2->has_body(e); }

#define GAMUT_PHYS_DISPATCH(call) (impl_->w2->has_body(e) ? impl_->w2->call : impl_->w3->call)

math::Vec3 PhysicsWorld::linear_velocity(Entity e) const { return GAMUT_PHYS_DISPATCH(linear_velocity(e)); }
void PhysicsWorld::set_linear_velocity(Entity e, math::Vec3 v) { GAMUT_PHYS_DISPATCH(set_linear_velocity(e, v)); }
math::Vec3 PhysicsWorld::angular_velocity(Entity e) const { return GAMUT_PHYS_DISPATCH(angular_velocity(e)); }
std::optional<BodyMassProperties> PhysicsWorld::mass_properties(Entity e) const { return impl_->w3->mass_properties(e); }
void PhysicsWorld::set_angular_velocity(Entity e, math::Vec3 v) { GAMUT_PHYS_DISPATCH(set_angular_velocity(e, v)); }
void PhysicsWorld::add_force(Entity e, math::Vec3 f) { GAMUT_PHYS_DISPATCH(add_force(e, f)); }
void PhysicsWorld::add_impulse(Entity e, math::Vec3 i) { GAMUT_PHYS_DISPATCH(add_impulse(e, i)); }
void PhysicsWorld::add_torque(Entity e, math::Vec3 t) { GAMUT_PHYS_DISPATCH(add_torque(e, t)); }
void PhysicsWorld::add_angular_impulse(Entity e, math::Vec3 i) { GAMUT_PHYS_DISPATCH(add_angular_impulse(e, i)); }

#undef GAMUT_PHYS_DISPATCH

void PhysicsWorld::move_character(Entity e, math::Vec3 v) {
    if (impl_->w2->has_character(e)) impl_->w2->move_character(e, v);
    else impl_->w3->move_character(e, v);
}
bool PhysicsWorld::jump_character(Entity e, float speed) {
    return impl_->w2->has_character(e) ? impl_->w2->jump_character(e, speed) : impl_->w3->jump_character(e, speed);
}
void PhysicsWorld::add_character_velocity(Entity e, math::Vec3 dv) { impl_->w3->add_character_velocity(e, dv); }
bool PhysicsWorld::set_character_height(Entity e, float height) { return impl_->w3->set_character_height(e, height); }
bool PhysicsWorld::set_character_size(Entity e, float height, float radius) {
    return impl_->w3->set_character_size(e, height, radius);
}
std::optional<bool> PhysicsWorld::touching(const scene::Scene& scene, Entity a, Entity b, float margin) const {
    if (impl_->w2->has_body(a) && impl_->w2->has_body(b)) return impl_->w2->touching(scene, a, b, margin);
    return impl_->w3->touching(scene, a, b, margin);
}
CharacterState PhysicsWorld::character_state(Entity e) const {
    return impl_->w2->has_character(e) ? impl_->w2->character_state(e) : impl_->w3->character_state(e);
}
bool PhysicsWorld::drop_through(Entity e, float seconds) { return impl_->w2->drop_through(e, seconds); }
RagdollState PhysicsWorld::ragdoll_state(Entity root) const { return impl_->w3->ragdoll_state(root); }
WaterContact PhysicsWorld::water_contact(Entity e) const {
    return impl_->w2->has_body(e) ? impl_->w2->water_contact(e) : impl_->w3->water_contact(e);
}
ClothState PhysicsWorld::cloth_state(Entity e) const { return impl_->w3->cloth_state(e); }
void PhysicsWorld::add_cloth_impulse(Entity e, math::Vec3 point, math::Vec3 velocity, float radius) {
    impl_->w3->add_cloth_impulse(e, point, velocity, radius);
}
void PhysicsWorld::set_vehicle_input(Entity e, const VehicleInput& input) { impl_->w3->set_vehicle_input(e, input); }
VehicleInput PhysicsWorld::vehicle_input(Entity e) const { return impl_->w3->vehicle_input(e); }
VehicleState PhysicsWorld::vehicle_state(Entity e) const { return impl_->w3->vehicle_state(e); }
void PhysicsWorld::set_ragdoll_mode(scene::Scene& scene, Entity root, RagdollComponent::Mode mode) {
    if (auto* r = scene.world().get<RagdollComponent>(root)) r->mode = mode;
}
Entity PhysicsWorld::ragdoll_of(Entity bone) const { return impl_->w3->ragdoll_of(bone); }
bool PhysicsWorld::ragdoll_bones(Entity root, std::vector<RagdollBoneState>& out) const {
    return impl_->w3->ragdoll_bones(root, out);
}
std::vector<RagdollBoneState> PhysicsWorld::ragdoll_bones(Entity root) const {
    std::vector<RagdollBoneState> out;
    impl_->w3->ragdoll_bones(root, out);
    return out;
}
bool PhysicsWorld::set_ragdoll_bone_drive(Entity root, std::size_t bone, const RagdollBoneDrive& drive) {
    return impl_->w3->set_ragdoll_bone_drive(root, bone, drive);
}
bool PhysicsWorld::add_ragdoll_joint_torque(Entity root, std::size_t bone, math::Vec3 torque) {
    return impl_->w3->add_ragdoll_joint_torque(root, bone, torque);
}
RagdollGetUp PhysicsWorld::begin_ragdoll_get_up(scene::Scene& scene, Entity root, float blend_seconds) {
    return impl_->w3->begin_get_up(scene, root, blend_seconds);
}
void PhysicsWorld::update_ragdoll_poses(scene::Scene& scene) {
    GAMUT_PROFILE_SCOPE("physics.ragdoll_pose");
    impl_->w3->write_ragdolls(scene);
}

JointState PhysicsWorld::joint_state(Entity e) const {
    return impl_->w2->has_joint(e) ? impl_->w2->joint_state(e) : impl_->w3->joint_state(e);
}
void PhysicsWorld::set_joint_motor(scene::Scene& scene, Entity e, bool enabled, float speed) {
    if (auto* j = scene.world().get<JointComponent>(e)) {
        j->motor = enabled;
        j->motor_speed = speed;
    }
    if (auto* j = scene.world().get<Joint2DComponent>(e)) {
        j->motor = enabled;
        j->motor_speed = speed;
    }
    impl_->w3->set_joint_motor(e, enabled, speed);
    impl_->w2->set_joint_motor(e, enabled, speed);
}

void PhysicsWorld::set_gravity(math::Vec3 g) { impl_->w3->set_gravity(g); }
void PhysicsWorld::set_gravity_2d(math::Vec2 g) { impl_->w2->set_gravity(g); }
math::Vec3 PhysicsWorld::gravity() const { return impl_->w3->gravity(); }
math::Vec2 PhysicsWorld::gravity_2d() const { return impl_->w2->gravity(); }

void PhysicsWorld::set_mesh_provider(CollisionMeshProvider provider) {
    impl_->meshes.set_provider(std::move(provider));
    impl_->w3->invalidate_meshes();
}
CollisionMeshCache& PhysicsWorld::mesh_cache() noexcept { return impl_->meshes; }
void PhysicsWorld::invalidate_mesh(const Uuid& model) {
    impl_->meshes.invalidate(model);
    impl_->w3->invalidate_meshes();
}

PhysicsStats PhysicsWorld::stats() const {
    PhysicsStats s;
    impl_->w3->stats(s);
    impl_->w2->stats(s);
    return s;
}

// ---- systems and binding --------------------------------------------------------------------------

namespace {
struct Binding {
    PhysicsWorld* world{nullptr};
};
} // namespace

void bind(scene::Scene& scene, PhysicsWorld* world) {
    if (auto* b = scene.world().resource<Binding>()) b->world = world;
    else scene.world().set_resource<Binding>().world = world;
    // Geometry queries for modules that do not link physics (audio occlusion, ADR-0096).
    if (!world) {
        gameplay::set_segment_query(scene, {});
        return;
    }
    gameplay::set_segment_query(scene, [world](math::Vec3 from, math::Vec3 to, std::size_t max_hits, std::vector<gameplay::SegmentHit>& out) {
        const math::Vec3 d = to - from;
        const float len = math::length(d);
        if (len <= 1e-6f) return;
        const std::size_t first = out.size();
        for (const RaycastHit& h : world->raycast_all(from, d, len, kAllLayers, max_hits))
            out.push_back({h.entity, h.distance, h.normal});
        // 2D colliders block too (ADR-1352): they extrude along Z without end, so the segment is
        // traced in its XY projection and each hit keeps its fraction of the full 3D length.
        const float len2 = std::sqrt(d.x * d.x + d.y * d.y);
        if (len2 > 1e-6f) {
            const std::vector<RaycastHit> flat =
                world->raycast_all_2d({from.x, from.y}, {d.x, d.y}, len2, kAllLayers, max_hits);
            if (!flat.empty()) {
                for (const RaycastHit& h : flat) out.push_back({h.entity, h.distance / len2 * len, h.normal});
                std::stable_sort(out.begin() + static_cast<std::ptrdiff_t>(first), out.end(),
                                 [](const gameplay::SegmentHit& a, const gameplay::SegmentHit& b) { return a.distance < b.distance; });
                if (out.size() - first > max_hits) out.resize(first + max_hits);
            }
        }
    });
}

PhysicsWorld* world_of(scene::Scene& scene) {
    const auto* b = scene.world().resource<Binding>();
    return b ? b->world : nullptr;
}

namespace {

// Capture digests: velocities of moving bodies and characters, so a replay names a body that
// moves differently before its position drifts.
void physics_probe(const scene::Scene& cs, std::vector<std::string>& lines) {
    auto& s = const_cast<scene::Scene&>(cs); // read-only
    const PhysicsWorld* w = world_of(s);
    if (!w) return;
    auto& ecs = s.world();
    ecs.each<RigidBodyComponent>([&](Entity e, RigidBodyComponent& rb) {
        if (rb.type == BodyType::Static) return;
        lines.push_back(gameplay::probe_line(s, e, "physics.velocity", gameplay::probe_vector(w->linear_velocity(e))));
        lines.push_back(gameplay::probe_line(s, e, "physics.spin", gameplay::probe_vector(w->angular_velocity(e))));
    });
    ecs.each<RigidBody2DComponent>([&](Entity e, RigidBody2DComponent& rb) {
        if (rb.type == BodyType::Static) return;
        const math::Vec3 v = w->linear_velocity(e);
        lines.push_back(gameplay::probe_line(s, e, "physics.velocity", gameplay::probe_vector(math::Vec2{v.x, v.y})));
        lines.push_back(gameplay::probe_line(s, e, "physics.spin", gameplay::probe_number(w->angular_velocity(e).z)));
    });
    auto character = [&](Entity e) {
        const CharacterState c = w->character_state(e);
        if (!c.valid) return;
        lines.push_back(gameplay::probe_line(s, e, "physics.velocity", gameplay::probe_vector(c.velocity)));
        lines.push_back(gameplay::probe_line(s, e, "physics.grounded", c.grounded ? "true" : "false"));
    };
    ecs.each<CharacterControllerComponent>([&](Entity e, CharacterControllerComponent&) { character(e); });
    ecs.each<CharacterController2DComponent>([&](Entity e, CharacterController2DComponent&) { character(e); });
}

} // namespace

VehicleInput vehicle_input_from(const gameplay::InputSource* in, float speed) {
    VehicleInput v;
    if (!in) return v;
    auto key = [&](const char* a, const char* b) { return in->key_down(a) || in->key_down(b) ? 1.0f : 0.0f; };
    float throttle = key("W", "Up") - key("S", "Down");
    float steer = key("D", "Right") - key("A", "Left");
    float handbrake = in->key_down("Space") ? 1.0f : 0.0f;
    if (in->gamepad_connected(0)) {
        const float rt = in->gamepad_axis(0, gameplay::gamepad_axis_index("RightTrigger"));
        const float lt = in->gamepad_axis(0, gameplay::gamepad_axis_index("LeftTrigger"));
        const float lx = in->gamepad_axis(0, gameplay::gamepad_axis_index("LeftX"));
        throttle += rt - lt;
        if (std::abs(lx) > 0.15f) steer += lx;
        if (in->gamepad_button(0, gameplay::gamepad_button_index("South"))) handbrake = 1.0f;
    }
    throttle = std::clamp(throttle, -1.0f, 1.0f);
    // Pressing against the direction of travel brakes first; below 1 m/s it drives that way.
    if ((throttle < 0 && speed > 1.0f) || (throttle > 0 && speed < -1.0f)) {
        v.brake = std::abs(throttle);
        throttle = 0;
    }
    v.forward = throttle;
    v.steer = std::clamp(steer, -1.0f, 1.0f);
    v.handbrake = handbrake;
    return v;
}

void add_physics_systems(gameplay::Simulation& sim, PhysicsWorld& world) {
    gameplay::register_state_probe("physics", physics_probe);
    PhysicsWorld* w = &world;
    sim.add_system("physics.begin_frame", gameplay::Phase::PreUpdate, [w](scene::Scene& scene, const gameplay::FrameTime&) {
        if (world_of(scene) != w) bind(scene, w);
        w->begin_frame();
    });
    // Vehicles with player_input read the keyboard and pad 0 (or the entity's routed input).
    gameplay::Simulation* simp = &sim;
    sim.add_system("physics.vehicle_input", gameplay::Phase::PreUpdate, [w, simp](scene::Scene& scene, const gameplay::FrameTime&) {
        scene.world().each<VehicleComponent>([&](Entity e, VehicleComponent& vc) {
            if (!vc.player_input) return;
            const gameplay::InputSource* in = simp->input;
            if (const auto* r = scene.world().resource<gameplay::InputRouting>(); r && r->route) in = r->route(e, in);
            w->set_vehicle_input(e, vehicle_input_from(in, w->vehicle_state(e).speed));
        });
    });
    sim.add_system("physics.step", gameplay::Phase::FixedUpdate, [w](scene::Scene& scene, const gameplay::FrameTime& t) {
        if (world_of(scene) != w) bind(scene, w);
        w->step(scene, static_cast<float>(t.dt));
    });
    // After animation (Phase::Update): ragdoll bones show the simulation.
    sim.add_system("physics.ragdoll_pose", gameplay::Phase::PostUpdate, [w](scene::Scene& scene, const gameplay::FrameTime&) {
        w->update_ragdoll_poses(scene);
    });
}

// ---- collider wireframes ----------------------------------------------------------------------------

namespace {

constexpr math::Color kStatic{0.35f, 0.8f, 0.45f, 1.0f};
constexpr math::Color kDynamic{0.3f, 0.65f, 1.0f, 1.0f};
constexpr math::Color kKinematic{1.0f, 0.75f, 0.25f, 1.0f};
constexpr math::Color kTrigger{0.95f, 0.35f, 0.85f, 1.0f};
constexpr math::Color kCharacter{0.3f, 0.95f, 0.95f, 1.0f};
constexpr math::Color kJoint{1.0f, 0.95f, 0.3f, 1.0f};

math::Color color_for(bool trigger, const BodyType* type) {
    if (trigger) return kTrigger;
    if (!type) return kStatic;
    switch (*type) {
    case BodyType::Dynamic: return kDynamic;
    case BodyType::Kinematic: return kKinematic;
    default: return kStatic;
    }
}

struct Emitter {
    std::vector<DebugLine>& out;
    math::Mat4 m;
    math::Color color;
    math::Vec3 xf(math::Vec3 p) const {
        const math::Vec4 r = m * math::Vec4{p.x, p.y, p.z, 1.0f};
        return {r.x, r.y, r.z};
    }
    void line(math::Vec3 a, math::Vec3 b) { out.push_back({xf(a), xf(b), color}); }
    void circle(math::Vec3 c, math::Vec3 u, math::Vec3 v, float r, int seg = 24, float a0 = 0,
                float a1 = 2.0f * std::numbers::pi_v<float>) {
        math::Vec3 prev = c + u * (r * std::cos(a0)) + v * (r * std::sin(a0));
        for (int i = 1; i <= seg; ++i) {
            const float a = a0 + (a1 - a0) * static_cast<float>(i) / static_cast<float>(seg);
            const math::Vec3 p = c + u * (r * std::cos(a)) + v * (r * std::sin(a));
            line(prev, p);
            prev = p;
        }
    }
    void capsule(math::Vec3 o, float radius, float height) {
        constexpr float pi = std::numbers::pi_v<float>;
        const math::Vec3 X{1, 0, 0}, Y{0, 1, 0}, Z{0, 0, 1};
        const float half = std::max(0.0f, height * 0.5f - radius);
        const math::Vec3 top = o + Y * half, bottom = o - Y * half;
        circle(top, X, Z, radius);
        circle(bottom, X, Z, radius);
        circle(top, X, Y, radius, 12, 0, pi);
        circle(top, Z, Y, radius, 12, 0, pi);
        circle(bottom, X, Y, radius, 12, pi, 2 * pi);
        circle(bottom, Z, Y, radius, 12, pi, 2 * pi);
        for (math::Vec3 d : {X, X * -1.0f, Z, Z * -1.0f}) line(top + d * radius, bottom + d * radius);
    }
    void box(math::Vec3 c, math::Vec3 h) {
        math::Vec3 p[8];
        for (int i = 0; i < 8; ++i)
            p[i] = c + math::Vec3{(i & 1) ? h.x : -h.x, (i & 2) ? h.y : -h.y, (i & 4) ? h.z : -h.z};
        static constexpr int edges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3},
                                             {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
        for (const auto& e : edges) line(p[e[0]], p[e[1]]);
    }
};

bool nearly_equal_points(math::Vec3 a, math::Vec3 b) { return math::length(a - b) < 1e-4f; }

} // namespace

void collider_lines(scene::Scene& scene, std::vector<DebugLine>& out, Entity only, CollisionMeshCache* meshes) {
    constexpr float pi = std::numbers::pi_v<float>;
    const math::Vec3 X{1, 0, 0}, Y{0, 1, 0}, Z{0, 0, 1};
    detail::ragdoll_lines(scene, out, only);
    scene.world().each<CharacterControllerComponent>([&](Entity e, CharacterControllerComponent& c) {
        if (!only.is_null() && e != only) return;
        // Characters stay upright: draw at the world position without the entity's rotation/scale.
        const math::Vec3 feet = scene.world_matrix(e).transform_point({});
        Emitter em{out, math::Mat4::trs(feet, {}, {1, 1, 1}), kCharacter};
        em.capsule({0, c.height * 0.5f, 0}, c.radius, std::max(c.height, 2 * c.radius));
        em.line({0, 0, 0}, {0, 0, c.radius * 1.5f}); // forward hint
    });
    scene.world().each<JointComponent>([&](Entity e, JointComponent& j) {
        if (!only.is_null() && e != only) return;
        const math::Mat4 m = scene.world_matrix(e);
        const math::Vec3 a = m.transform_point(j.anchor);
        Emitter em{out, math::Mat4::trs(a, {}, {1, 1, 1}), kJoint};
        constexpr float s = 0.12f;
        em.line(X * -s, X * s);
        em.line(Y * -s, Y * s);
        em.line(Z * -s, Z * s);
        if (j.type == JointComponent::Type::Hinge || j.type == JointComponent::Type::Slider) {
            math::Vec3 axis = m.transform_point(j.axis) - m.transform_point({});
            if (math::length(axis) > 1e-6f) em.line(axis * -0.4f / math::length(axis), axis * 0.4f / math::length(axis));
        }
        // Line to the connected body (or the world point for distance joints).
        math::Vec3 to = a;
        if (!j.connected.is_nil()) {
            const Entity o = scene.find(j.connected);
            if (!o.is_null() && scene.world().alive(o))
                to = scene.world_matrix(o).transform_point(j.type == JointComponent::Type::Distance ? j.connected_anchor
                                                                                                   : math::Vec3{});
        } else if (j.type == JointComponent::Type::Distance) {
            to = j.connected_anchor;
        }
        if (!nearly_equal_points(a, to)) out.push_back({a, to, kJoint});
    });
    scene.world().each<ColliderComponent>([&](Entity e, ColliderComponent& c) {
        if (!only.is_null() && e != only) return;
        if (scene.world().get<CharacterControllerComponent>(e)) return;
        const auto* rb = scene.world().get<RigidBodyComponent>(e);
        Emitter em{out, scene.world_matrix(e), color_for(c.is_trigger, rb ? &rb->type : nullptr)};
        const math::Vec3 o = c.offset;
        switch (c.shape) {
        case ColliderComponent::Shape::Box: em.box(o, c.size * 0.5f); break;
        case ColliderComponent::Shape::Sphere:
            em.circle(o, X, Y, c.radius);
            em.circle(o, X, Z, c.radius);
            em.circle(o, Y, Z, c.radius);
            break;
        case ColliderComponent::Shape::Capsule: em.capsule(o, c.radius, c.height); break;
        case ColliderComponent::Shape::Cylinder: {
            const float half = c.height * 0.5f;
            const math::Vec3 top = o + Y * half, bottom = o - Y * half;
            em.circle(top, X, Z, c.radius);
            em.circle(bottom, X, Z, c.radius);
            for (math::Vec3 d : {X, X * -1.0f, Z, Z * -1.0f}) em.line(top + d * c.radius, bottom + d * c.radius);
            break;
        }
        case ColliderComponent::Shape::Convex:
        case ColliderComponent::Shape::Mesh: {
            const auto mesh = meshes ? meshes->resolve(scene, e, c) : nullptr;
            if (!mesh) break;
            constexpr std::size_t kMaxTriangles = 4096;
            // ADR-1563: each shared edge once (about half the lines of three per triangle).
            const std::vector<std::uint32_t>& edges = meshes->wire_edges(mesh, kMaxTriangles);
            out.reserve(out.size() + edges.size() / 2);
            for (std::size_t i = 0; i + 1 < edges.size(); i += 2)
                em.line(o + mesh->positions[edges[i]], o + mesh->positions[edges[i + 1]]);
            break;
        }
        }
    });
    scene.world().each<CharacterController2DComponent>([&](Entity e, CharacterController2DComponent& c) {
        if (!only.is_null() && e != only) return;
        // 2D characters stay upright and are centred on the entity origin.
        const math::Vec3 centre = scene.world_matrix(e).transform_point({});
        Emitter em{out, math::Mat4::trs(centre, {}, {1, 1, 1}), kCharacter};
        const float r = std::max(0.01f, c.size.x * 0.5f);
        const float half = std::max(0.0f, c.size.y * 0.5f - r);
        em.circle(Y * half, X, Y, r, 12, 0, pi);
        em.circle(Y * -half, X, Y, r, 12, pi, 2 * pi);
        em.line(Y * half + X * r, Y * -half + X * r);
        em.line(Y * half - X * r, Y * -half - X * r);
    });
    scene.world().each<Joint2DComponent>([&](Entity e, Joint2DComponent& j) {
        if (!only.is_null() && e != only) return;
        const math::Mat4 m = scene.world_matrix(e);
        const math::Vec3 a = m.transform_point({j.anchor.x, j.anchor.y, 0});
        Emitter em{out, math::Mat4::trs(a, {}, {1, 1, 1}), kJoint};
        constexpr float s = 0.12f;
        if (j.type == Joint2DComponent::Type::Revolute || j.type == Joint2DComponent::Type::Wheel) em.circle({}, X, Y, s, 12);
        em.line(X * -s, X * s);
        em.line(Y * -s, Y * s);
        if (j.type == Joint2DComponent::Type::Prismatic || j.type == Joint2DComponent::Type::Wheel) {
            const math::Vec3 axis = m.transform_point({j.axis.x, j.axis.y, 0}) - m.transform_point({});
            if (math::length(axis) > 1e-6f) em.line(axis * -0.4f / math::length(axis), axis * 0.4f / math::length(axis));
        }
        const bool distance = j.type == Joint2DComponent::Type::Distance;
        const math::Vec3 local{j.connected_anchor.x, j.connected_anchor.y, 0};
        math::Vec3 to = a;
        if (!j.connected.is_nil()) {
            const Entity o = scene.find(j.connected);
            if (!o.is_null() && scene.world().alive(o)) to = scene.world_matrix(o).transform_point(distance ? local : math::Vec3{});
        } else if (distance) {
            to = local;
        }
        if (!nearly_equal_points(a, to)) out.push_back({a, to, kJoint});
    });
    scene.world().each<Collider2DComponent>([&](Entity e, Collider2DComponent& c) {
        if (!only.is_null() && e != only) return;
        if (scene.world().get<CharacterController2DComponent>(e)) return;
        if (c.one_way) {
            // An arrow along the pass-through direction (local +Y).
            Emitter arrow{out, scene.world_matrix(e), kKinematic};
            const math::Vec3 o{c.offset.x, c.offset.y, 0};
            const float len = std::max(0.2f, std::min(0.5f, c.size.y));
            arrow.line(o, o + Y * len);
            arrow.line(o + Y * len, o + Y * (len * 0.6f) + X * (len * 0.3f));
            arrow.line(o + Y * len, o + Y * (len * 0.6f) - X * (len * 0.3f));
        }
        const auto* rb = scene.world().get<RigidBody2DComponent>(e);
        Emitter em{out, scene.world_matrix(e), color_for(c.is_trigger, rb ? &rb->type : nullptr)};
        const math::Vec3 o{c.offset.x, c.offset.y, 0};
        switch (c.shape) {
        case Collider2DComponent::Shape::Box: {
            const math::Vec3 h{c.size.x * 0.5f, c.size.y * 0.5f, 0};
            const math::Vec3 p[4] = {o + math::Vec3{-h.x, -h.y, 0}, o + math::Vec3{h.x, -h.y, 0},
                                     o + math::Vec3{h.x, h.y, 0}, o + math::Vec3{-h.x, h.y, 0}};
            for (int i = 0; i < 4; ++i) em.line(p[i], p[(i + 1) % 4]);
            break;
        }
        case Collider2DComponent::Shape::Circle:
            em.circle(o, X, Y, c.radius);
            em.line(o, o + X * c.radius); // shows rotation
            break;
        case Collider2DComponent::Shape::Capsule: {
            const float r = c.size.x * 0.5f;
            const float half = std::max(0.0f, c.size.y * 0.5f - r);
            const math::Vec3 top = o + Y * half, bottom = o - Y * half;
            em.circle(top, X, Y, r, 12, 0, pi);
            em.circle(bottom, X, Y, r, 12, pi, 2 * pi);
            em.line(top + X * r, bottom + X * r);
            em.line(top - X * r, bottom - X * r);
            break;
        }
        case Collider2DComponent::Shape::Polygon:
        case Collider2DComponent::Shape::Chain: {
            const std::size_t n = c.points.size();
            const bool closed = c.shape == Collider2DComponent::Shape::Polygon || c.loop;
            const auto at = [&](std::size_t i) { return o + math::Vec3{c.points[i].x, c.points[i].y, 0}; };
            for (std::size_t i = 0; i + 1 < n || (closed && n > 2 && i < n); ++i) em.line(at(i), at((i + 1) % n));
            if (c.shape == Collider2DComponent::Shape::Chain && n >= 2) {
                // Ticks on the solid side: left of the direction for open chains, out (or in) for loops.
                float area = 0;
                for (std::size_t i = 0; i < n; ++i) area += c.points[i].x * c.points[(i + 1) % n].y - c.points[(i + 1) % n].x * c.points[i].y;
                const float side = c.loop ? ((area > 0) != c.inside ? -1.0f : 1.0f) : 1.0f; // +1 = left
                for (std::size_t i = 0; i + 1 < n || (c.loop && n > 2 && i < n); ++i) {
                    const math::Vec3 a = at(i), b = at((i + 1) % n), d = b - a;
                    const float len = math::length(d);
                    if (len <= 1e-6f) continue;
                    const math::Vec3 left{-d.y / len, d.x / len, 0};
                    const math::Vec3 mid = (a + b) * 0.5f;
                    em.line(mid, mid + left * (side * std::min(0.25f, len * 0.25f)));
                }
            }
            break;
        }
        }
    });
}

} // namespace gamut::physics
