// SPDX-License-Identifier: Apache-2.0
// Private interfaces shared by the physics backends.
#pragma once
#include "gamut/physics/physics.hpp"

#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gamut::physics::detail {

struct Pose {
    math::Vec3 position;
    math::Quat rotation;
    math::Vec3 scale{1, 1, 1};
};

// World-space pose of an entity computed from its Transform chain (not WorldTransform, which
// may be a frame old while gameplay code is running).
Pose world_pose(const scene::Scene& scene, Entity e);
// Same, from the entity's own Hierarchy and Transform (null when it has none), for callers that
// already hold its component columns.
Pose world_pose(const scene::Scene& scene, Entity e, const scene::Hierarchy* hierarchy, const scene::Transform* t);
// Writes a world-space position/rotation back into the entity's local Transform.
void write_world_pose(scene::Scene& scene, Entity e, math::Vec3 position, math::Quat rotation);

[[nodiscard]] inline bool nearly_equal(math::Vec3 a, math::Vec3 b, float eps = 1e-5f) {
    return std::abs(a.x - b.x) <= eps && std::abs(a.y - b.y) <= eps && std::abs(a.z - b.z) <= eps;
}
[[nodiscard]] inline bool nearly_equal(math::Quat a, math::Quat b, float eps = 1e-5f) {
    const float d = std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return d >= 1.0f - eps;
}
[[nodiscard]] inline math::Vec3 abs(math::Vec3 v) { return {std::abs(v.x), std::abs(v.y), std::abs(v.z)}; }
// Angle around +Z of a rotation (exact for pure Z rotations; projects others onto Z).
[[nodiscard]] inline float z_angle(math::Quat q) { return 2.0f * std::atan2(q.z, q.w); }
[[nodiscard]] inline math::Quat with_z_angle(math::Quat original, float angle) {
    // Keep any X/Y tilt authored on 2D entities (rare) by replacing only the twist about Z.
    const float current = z_angle(original);
    return math::normalize(math::Quat::axis_angle({0, 0, 1}, angle - current) * original);
}

[[nodiscard]] inline std::uint64_t encode(Entity e) noexcept {
    return (static_cast<std::uint64_t>(e.generation) << 32) | (static_cast<std::uint64_t>(e.index) + 1u);
}
[[nodiscard]] inline Entity decode(std::uint64_t v) noexcept {
    if (v == 0) return {};
    return Entity{static_cast<std::uint32_t>((v & 0xFFFFFFFFu) - 1u), static_cast<std::uint32_t>(v >> 32)};
}

void sort_events(std::vector<ContactEvent>& events);

// Ragdoll bone geometry: the shape runs from the bone origin along `dir` for `length` metres, towards
// the first child bone, or continuing the direction from the parent bone on leaves.
void ragdoll_bone_axis(const Pose& self, const Pose* child, const Pose* parent, const RagdollBoneComponent& bone,
                       math::Vec3& dir, float& length);
// A leaf bone's tip: its first plain (non-bone) child entity away from its origin, e.g. a toe or
// head-top end joint, or null. The bone's shape runs towards it (ADR-1310).
Entity ragdoll_tip(const scene::Scene& scene, Entity bone);
// Wireframes of every RagdollBone (collider_lines).
void ragdoll_lines(scene::Scene& scene, std::vector<DebugLine>& out, Entity only);

// ---- destruction (destruction.cpp) ----
struct DestructionState {
    struct Damage {
        Entity entity;
        math::Vec3 point;
        float impulse{0};
    };
    struct Cached {
        std::uint64_t key{0}; // source geometry + pieces + seed
        std::shared_ptr<const Fracture> fracture;
        std::vector<std::shared_ptr<const scene::ProceduralMesh>> meshes; // per piece, centred on its centroid
    };
    std::vector<Damage> pending;
    std::unordered_map<Uuid, Cached, UuidHash> cache;
    std::unordered_set<Uuid, UuidHash> warned;
    std::filesystem::path decomposition_cache; // PhysicsSettings::decomposition_cache (concave fractures)
    // The owner's fracture, recomputed when its geometry or settings changed; null on failure.
    const Cached* fracture_of(scene::Scene& scene, Entity owner, CollisionMeshCache& meshes);
};
// Turns this step's contacts and queued damage into breaks, frees fragments, drops unsupported
// islands and retires debris.
void destruction_step(scene::Scene& scene, PhysicsWorld& world, DestructionState& state, CollisionMeshCache& meshes,
                      const std::vector<ContactEvent>& events, float dt);
std::size_t restore_fragments(scene::Scene& scene, DestructionState& state, CollisionMeshCache& meshes);

// ---- 3D backend (Jolt) ----
class World3D {
public:
    // `meshes` resolves convex/mesh collider geometry and must outlive the world.
    static std::unique_ptr<World3D> create(const PhysicsSettings& settings, CollisionMeshCache* meshes);
    virtual ~World3D() = default;
    // Rebuilds every convex/mesh body on the next sync (provider changed, model reimported).
    virtual void invalidate_meshes() = 0;
    virtual void sync(scene::Scene& scene, float dt) = 0;
    virtual void step(scene::Scene& scene, float dt, std::vector<ContactEvent>& events) = 0;
    virtual void clear() = 0;
    [[nodiscard]] virtual bool has_body(Entity e) const = 0;
    [[nodiscard]] virtual std::optional<RaycastHit> raycast(math::Vec3 o, math::Vec3 d, float max, std::uint32_t mask,
                                                            Entity ignore) const = 0;
    [[nodiscard]] virtual std::vector<RaycastHit> raycast_all(math::Vec3 o, math::Vec3 d, float max, std::uint32_t mask,
                                                              std::size_t max_hits) const = 0;
    [[nodiscard]] virtual std::vector<Entity> overlap_sphere(math::Vec3 c, float r, std::uint32_t mask) const = 0;
    [[nodiscard]] virtual std::vector<Entity> overlap_box(math::Vec3 c, math::Vec3 h, math::Quat q,
                                                          std::uint32_t mask) const = 0;
    [[nodiscard]] virtual math::Vec3 linear_velocity(Entity e) const = 0;
    virtual void set_linear_velocity(Entity e, math::Vec3 v) = 0;
    [[nodiscard]] virtual math::Vec3 angular_velocity(Entity e) const = 0;
    [[nodiscard]] virtual std::optional<BodyMassProperties> mass_properties(Entity e) const = 0;
    virtual void set_angular_velocity(Entity e, math::Vec3 v) = 0;
    virtual void add_force(Entity e, math::Vec3 f) = 0;
    virtual void add_impulse(Entity e, math::Vec3 i) = 0;
    virtual void add_torque(Entity e, math::Vec3 t) = 0;
    virtual void add_angular_impulse(Entity e, math::Vec3 i) = 0;
    virtual void move_character(Entity e, math::Vec3 v) = 0;
    virtual bool jump_character(Entity e, float speed) = 0;
    virtual void add_character_velocity(Entity e, math::Vec3 dv) = 0;
    virtual bool set_character_height(Entity e, float height) = 0;
    virtual bool set_character_size(Entity e, float height, float radius) = 0;
    [[nodiscard]] virtual std::optional<bool> touching(const scene::Scene& scene, Entity a, Entity b, float margin) const = 0;
    [[nodiscard]] virtual CharacterState character_state(Entity e) const = 0;
    [[nodiscard]] virtual JointState joint_state(Entity e) const = 0;
    virtual void set_joint_motor(Entity e, bool enabled, float speed) = 0;
    [[nodiscard]] virtual RagdollState ragdoll_state(Entity root) const = 0;
    [[nodiscard]] virtual Entity ragdoll_of(Entity bone) const = 0;
    virtual bool ragdoll_bones(Entity root, std::vector<RagdollBoneState>& out) const = 0;
    virtual bool set_ragdoll_bone_drive(Entity root, std::size_t bone, const RagdollBoneDrive& drive) = 0;
    virtual bool add_ragdoll_joint_torque(Entity root, std::size_t bone, math::Vec3 torque) = 0;
    virtual RagdollGetUp begin_get_up(scene::Scene& scene, Entity root, float blend_seconds) = 0;
    [[nodiscard]] virtual WaterContact water_contact(Entity e) const = 0;
    virtual void set_vehicle_input(Entity e, const VehicleInput& input) = 0;
    [[nodiscard]] virtual VehicleInput vehicle_input(Entity e) const = 0;
    [[nodiscard]] virtual VehicleState vehicle_state(Entity e) const = 0;
    [[nodiscard]] virtual ClothState cloth_state(Entity e) const = 0;
    virtual void add_cloth_impulse(Entity e, math::Vec3 point, math::Vec3 velocity, float radius) = 0;
    // Captures the animated bone pose and writes the simulated one (Phase::PostUpdate).
    virtual void write_ragdolls(scene::Scene& scene) = 0;
    virtual void set_gravity(math::Vec3 g) = 0;
    [[nodiscard]] virtual math::Vec3 gravity() const = 0;
    virtual void stats(PhysicsStats& out) const = 0;
};

// ---- 2D backend (Box2D) ----
class World2D {
public:
    static std::unique_ptr<World2D> create(const PhysicsSettings& settings);
    virtual ~World2D() = default;
    virtual void sync(scene::Scene& scene, float dt) = 0;
    virtual void step(scene::Scene& scene, float dt, std::vector<ContactEvent>& events) = 0;
    virtual void clear() = 0;
    [[nodiscard]] virtual bool has_body(Entity e) const = 0;
    [[nodiscard]] virtual std::optional<RaycastHit> raycast(math::Vec2 o, math::Vec2 d, float max, std::uint32_t mask,
                                                            Entity ignore) const = 0;
    [[nodiscard]] virtual std::vector<RaycastHit> raycast_all(math::Vec2 o, math::Vec2 d, float max, std::uint32_t mask,
                                                              std::size_t max_hits) const = 0;
    [[nodiscard]] virtual std::vector<Entity> overlap_circle(math::Vec2 c, float r, std::uint32_t mask) const = 0;
    [[nodiscard]] virtual std::vector<Entity> overlap_box(math::Vec2 c, math::Vec2 h, float angle,
                                                          std::uint32_t mask) const = 0;
    [[nodiscard]] virtual math::Vec3 linear_velocity(Entity e) const = 0;
    virtual void set_linear_velocity(Entity e, math::Vec3 v) = 0;
    [[nodiscard]] virtual math::Vec3 angular_velocity(Entity e) const = 0;
    virtual void set_angular_velocity(Entity e, math::Vec3 v) = 0;
    virtual void add_force(Entity e, math::Vec3 f) = 0;
    virtual void add_impulse(Entity e, math::Vec3 i) = 0;
    virtual void add_torque(Entity e, math::Vec3 t) = 0;
    virtual void add_angular_impulse(Entity e, math::Vec3 i) = 0;
    [[nodiscard]] virtual bool has_character(Entity e) const = 0;
    virtual void move_character(Entity e, math::Vec3 v) = 0;
    virtual bool jump_character(Entity e, float speed) = 0;
    virtual bool drop_through(Entity e, float seconds) = 0;
    [[nodiscard]] virtual std::optional<bool> touching(const scene::Scene& scene, Entity a, Entity b, float margin) const = 0;
    [[nodiscard]] virtual CharacterState character_state(Entity e) const = 0;
    [[nodiscard]] virtual bool has_joint(Entity e) const = 0;
    [[nodiscard]] virtual JointState joint_state(Entity e) const = 0;
    virtual void set_joint_motor(Entity e, bool enabled, float speed) = 0;
    // Buoyancy (ADR-1343): the 2D body's last water contact.
    [[nodiscard]] virtual WaterContact water_contact(Entity e) const = 0;
    virtual void set_gravity(math::Vec2 g) = 0;
    [[nodiscard]] virtual math::Vec2 gravity() const = 0;
    virtual void stats(PhysicsStats& out) const = 0;
};

} // namespace gamut::physics::detail

namespace gamut::physics::detail {

// ---- cloth (cloth.cpp, ADR-0205) ----
// Particle grid of a ClothComponent in entity-local space: (segments_x + 1) * (segments_y + 1)
// particles, row-major from the top-left corner, with front triangles (counter-clockwise seen from
// +Z, diagonals alternating so folds have no preferred direction).
struct ClothGrid {
    std::uint32_t columns{0}, rows{0}; // particles per row / per column
    std::vector<math::Vec3> rest;
    std::vector<math::Vec2> uvs;
    std::vector<std::uint32_t> indices;
    std::vector<std::uint8_t> pinned; // one per particle
    std::uint32_t pinned_count{0};
};
// False (and an empty grid) for degenerate sizes; segment counts are clamped to 1..128.
bool cloth_grid(const ClothComponent& cloth, ClothGrid& out);
// Mesh of the grid with particles at `positions` (entity-local), smooth normals, and a mirrored
// back copy when `double_sided`. `normals` is scratch storage reused between calls.
std::shared_ptr<const scene::ProceduralMesh> cloth_mesh(const ClothGrid& grid, const std::vector<math::Vec3>& positions,
                                                        bool double_sided, std::vector<math::Vec3>& normals);
// Cloth self- and cloth-cloth collision (ADR-1284) on the particles of one or more sheets in a
// common frame. Particle i belongs to sheet `owner[i]`, keeps `radius[i]` (half its sheet's
// contact distance) and does not move when `pinned[i]`. A pair closer than the sum of its radii is
// pushed apart along the separation and loses its approaching speed, unless both are on one sheet
// and their (scaled) rest positions are within twice that distance: the cloth constraints own
// that neighbourhood. Returns the number of pairs resolved; `scratch` is reused between calls.
struct ClothParticles {
    std::vector<math::Vec3> rest, pos, vel;
    std::vector<std::uint8_t> pinned;
    std::vector<std::uint32_t> owner;
    std::vector<float> radius;
    void clear() {
        rest.clear(), pos.clear(), vel.clear(), pinned.clear(), owner.clear(), radius.clear();
    }
};
struct ClothSelfScratch {
    std::vector<std::uint32_t> cell_start, entries;
    std::vector<std::array<std::int64_t, 3>> cells;
};
std::uint32_t cloth_self_collide(ClothParticles& particles, ClothSelfScratch& scratch);
// The default self-collision distance: the smaller rest edge length of the grid.
[[nodiscard]] float cloth_spacing(const ClothComponent& cloth, math::Vec3 scale);
// Fields whose change rebuilds the soft body (the others are applied live).
[[nodiscard]] bool cloth_same_shape(const ClothComponent& a, const ClothComponent& b);

} // namespace gamut::physics::detail
