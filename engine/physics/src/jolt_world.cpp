// SPDX-License-Identifier: Apache-2.0
// 3D physics backend on Jolt Physics 5.7.0 (MIT). Jolt types never leave this file.
#include "internal.hpp"

#include "gamut/core/jobs.hpp"
#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/water.hpp"

#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/FixedSizeFreeList.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/JobSystemWithBarrier.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Body/MassProperties.h>
#include <Jolt/Physics/Character/CharacterVirtual.h>
#include <Jolt/Physics/Collision/GroupFilter.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionDispatch.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/CylinderShape.h>
#include <Jolt/Physics/Collision/Shape/DecoratedShape.h>
#include <Jolt/Physics/Collision/CollidePointResult.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/ScaledShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Constraints/DistanceConstraint.h>
#include <Jolt/Physics/Constraints/FixedConstraint.h>
#include <Jolt/Physics/Constraints/HingeConstraint.h>
#include <Jolt/Physics/Constraints/PointConstraint.h>
#include <Jolt/Physics/Constraints/SliderConstraint.h>
#include <Jolt/Physics/Constraints/SwingTwistConstraint.h>
#include <Jolt/Physics/Collision/GroupFilterTable.h>
#include <Jolt/Physics/Ragdoll/Ragdoll.h>
#include <Jolt/Skeleton/Skeleton.h>
#include <Jolt/Skeleton/SkeletonPose.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/SoftBody/SoftBodyCreationSettings.h>
#include <Jolt/Physics/SoftBody/SoftBodyMotionProperties.h>
#include <Jolt/Physics/SoftBody/SoftBodySharedSettings.h>
#include <Jolt/Physics/Vehicle/VehicleCollisionTester.h>
#include <Jolt/Physics/Vehicle/VehicleConstraint.h>
#include <Jolt/Physics/Vehicle/WheeledVehicleController.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <limits>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace gamut::physics::detail {

namespace {

// ---- process-wide Jolt registration (reference counted) ----------------------------------------

std::mutex g_jolt_mutex;
int g_jolt_users = 0;

void jolt_trace(const char* fmt, ...) {
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    GAMUT_LOG_DEBUG("physics", "jolt: {}", buf);
}

#ifdef JPH_ENABLE_ASSERTS
bool jolt_assert(const char* expr, const char* msg, const char* file, JPH::uint line) {
    GAMUT_LOG_ERROR("physics", "jolt assert {}:{}: {} {}", file, line, expr, msg ? msg : "");
    return false; // do not break into the debugger
}
#endif

void acquire_jolt() {
    std::lock_guard lock(g_jolt_mutex);
    if (g_jolt_users++ > 0) return;
    JPH::RegisterDefaultAllocator();
    JPH::Trace = jolt_trace;
    JPH_IF_ENABLE_ASSERTS(JPH::AssertFailed = jolt_assert;)
    JPH::Factory::sInstance = new JPH::Factory();
    JPH::RegisterTypes();
}

void release_jolt() {
    std::lock_guard lock(g_jolt_mutex);
    if (--g_jolt_users > 0) return;
    JPH::UnregisterTypes();
    delete JPH::Factory::sInstance;
    JPH::Factory::sInstance = nullptr;
}

// ---- layers -------------------------------------------------------------------------------------
// ObjectLayer (32 bits): [0..3] layer index, [4..19] collision mask, [20] moving.
constexpr JPH::BroadPhaseLayer kBpStatic{0};
constexpr JPH::BroadPhaseLayer kBpMoving{1};

constexpr JPH::ObjectLayer make_layer(std::uint32_t layer, std::uint32_t mask, bool moving) {
    return static_cast<JPH::ObjectLayer>((layer & 15u) | ((mask & 0xFFFFu) << 4) | (moving ? (1u << 20) : 0u));
}
constexpr std::uint32_t layer_index(JPH::ObjectLayer l) { return l & 15u; }
constexpr std::uint32_t layer_mask(JPH::ObjectLayer l) { return (l >> 4) & 0xFFFFu; }
constexpr bool layer_moving(JPH::ObjectLayer l) { return ((l >> 20) & 1u) != 0; }

class BroadPhaseLayers final : public JPH::BroadPhaseLayerInterface {
public:
    JPH::uint GetNumBroadPhaseLayers() const override { return 2; }
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer l) const override {
        return layer_moving(l) ? kBpMoving : kBpStatic;
    }
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer l) const override {
        return l == kBpMoving ? "moving" : "static";
    }
#endif
};

class ObjectVsBroadPhase final : public JPH::ObjectVsBroadPhaseLayerFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer l, JPH::BroadPhaseLayer bp) const override {
        return layer_moving(l) || bp == kBpMoving;
    }
};

class LayerPairs final : public JPH::ObjectLayerPairFilter {
public:
    explicit LayerPairs(const std::uint32_t* matrix) { std::copy(matrix, matrix + kMaxLayers, matrix_); }
    bool ShouldCollide(JPH::ObjectLayer a, JPH::ObjectLayer b) const override {
        if (!layer_moving(a) && !layer_moving(b)) return false;
        const std::uint32_t la = layer_index(a), lb = layer_index(b);
        return (layer_mask(a) & (1u << lb)) && (layer_mask(b) & (1u << la)) && (matrix_[la] & (1u << lb)) &&
               (matrix_[lb] & (1u << la));
    }

private:
    std::uint32_t matrix_[kMaxLayers]{};
};

// Query filters: a layer mask on the object layer plus an optional ignored body; triggers are
// never returned by queries (matches Box2D, where sensors do not participate in queries).
class QueryLayerFilter final : public JPH::ObjectLayerFilter {
public:
    explicit QueryLayerFilter(std::uint32_t mask) : mask_(mask) {}
    // ADR-2691: also filter as a body on object layer `as` would collide under `matrix`.
    QueryLayerFilter(std::uint32_t mask, JPH::ObjectLayer as, const std::uint32_t* matrix)
        : mask_(mask), as_(as), matrix_(matrix) {}
    bool ShouldCollide(JPH::ObjectLayer l) const override {
        const std::uint32_t li = layer_index(l);
        if ((mask_ & (1u << li)) == 0) return false;
        if (!matrix_) return true;
        const std::uint32_t la = layer_index(as_);
        return (layer_mask(as_) & (1u << li)) && (layer_mask(l) & (1u << la)) && (matrix_[la] & (1u << li)) &&
               (matrix_[li] & (1u << la));
    }

private:
    std::uint32_t mask_;
    JPH::ObjectLayer as_{0};
    const std::uint32_t* matrix_{nullptr};
};
class QueryBodyFilter final : public JPH::BodyFilter {
public:
    // `also` (optional): further ignored bodies, e.g. the ragdoll of the ignored entity.
    explicit QueryBodyFilter(JPH::BodyID ignore, const JPH::Array<JPH::BodyID>* also = nullptr) : ignore_(ignore), also_(also) {}
    bool ShouldCollide(const JPH::BodyID& id) const override {
        return id != ignore_ && (!also_ || std::find(also_->begin(), also_->end(), id) == also_->end());
    }
    bool ShouldCollideLocked(const JPH::Body& b) const override { return !b.IsSensor(); }

private:
    JPH::BodyID ignore_;
    const JPH::Array<JPH::BodyID>* also_;
};

// Disables collision between pairs of bodies joined by a Joint with collide_connected = false.
// Every Gamut body gets a unique group id; the pair set only changes in sync(), never while the
// solver runs, so the lookup needs no lock.
class JointPairFilter final : public JPH::GroupFilter {
public:
    static std::uint64_t key(JPH::CollisionGroup::GroupID a, JPH::CollisionGroup::GroupID b) {
        if (a > b) std::swap(a, b);
        return (static_cast<std::uint64_t>(a) << 32) | b;
    }
    bool CanCollide(const JPH::CollisionGroup& a, const JPH::CollisionGroup& b) const override {
        if (pairs_.empty()) return true;
        const auto it = pairs_.find(key(a.GetGroupID(), b.GetGroupID()));
        return it == pairs_.end() || it->second == 0;
    }
    void add(std::uint64_t k) { ++pairs_[k]; }
    void remove(std::uint64_t k) {
        if (auto it = pairs_.find(k); it != pairs_.end() && --it->second == 0) pairs_.erase(it);
    }
    void clear() { pairs_.clear(); }

private:
    std::unordered_map<std::uint64_t, int> pairs_;
};

// ---- Jolt job system on the Gamut work-stealing pool -------------------------------------------

class GamutJobs final : public JPH::JobSystemWithBarrier {
public:
    GamutJobs(jobs::JobSystem& jobs, JPH::uint max_jobs, JPH::uint max_barriers) : jobs_(jobs) {
        JobSystemWithBarrier::Init(max_barriers);
        free_.Init(max_jobs, max_jobs);
    }
    ~GamutJobs() override { jobs_.wait(in_flight_); }
    int GetMaxConcurrency() const override { return static_cast<int>(jobs_.worker_count()) + 1; }
    JPH::JobHandle CreateJob(const char* name, JPH::ColorArg color, const JobFunction& fn,
                             JPH::uint32 dependencies) override {
        Job* job = allocate(name, color, fn, dependencies);
        JPH::JobHandle handle(job);
        if (dependencies == 0) QueueJob(job);
        return handle;
    }
    void CreateJobs(const char* name, JPH::ColorArg color, const JobFunction& fn, JPH::JobHandle* out, JPH::uint32 count,
                    JPH::uint32 dependencies) override {
        for (JPH::uint32 i = 0; i < count; ++i) out[i] = JPH::JobHandle(allocate(name, color, fn, dependencies));
        if (dependencies == 0) QueueJobs(reinterpret_cast<Job**>(out), count);
    }
    void WaitForJobs(Barrier* barrier) override {
        JobSystemWithBarrier::WaitForJobs(barrier);
        // Jolt jobs may have been executed by the barrier; our wrappers still hold references.
        jobs_.wait(in_flight_);
    }

protected:
    void QueueJob(Job* job) override {
        job->AddRef();
        jobs_.submit(
            [job] {
                job->Execute();
                job->Release();
            },
            &in_flight_, jobs::Priority::High);
    }
    void QueueJobs(Job** list, JPH::uint count) override {
        for (JPH::uint i = 0; i < count; ++i) QueueJob(list[i]);
    }
    void FreeJob(Job* job) override { free_.DestructObject(job); }

private:
    Job* allocate(const char* name, JPH::ColorArg color, const JobFunction& fn, JPH::uint32 deps) {
        JPH::uint32 index;
        while ((index = free_.ConstructObject(name, color, this, fn, deps)) == decltype(free_)::cInvalidObjectIndex)
            std::this_thread::yield();
        return &free_.Get(index);
    }
    jobs::JobSystem& jobs_;
    jobs::Counter in_flight_;
    JPH::FixedSizeFreeList<Job> free_;
};

// ---- contact events -----------------------------------------------------------------------------

class Contacts final : public JPH::ContactListener {
public:
    explicit Contacts(const JPH::BodyInterface* bodies) : bodies_(bodies) {}
    void OnContactAdded(const JPH::Body& a, const JPH::Body& b, const JPH::ContactManifold& m,
                        JPH::ContactSettings&) override {
        ContactEvent ev;
        ev.kind = ContactEvent::Kind::Begin;
        ev.a = decode(a.GetUserData());
        ev.b = decode(b.GetUserData());
        ev.trigger = a.IsSensor() || b.IsSensor();
        if (!ev.trigger && m.mRelativeContactPointsOn1.size() > 0) {
            const JPH::RVec3 p = m.GetWorldSpaceContactPointOn1(0);
            ev.point = {static_cast<float>(p.GetX()), static_cast<float>(p.GetY()), static_cast<float>(p.GetZ())};
            ev.normal = {m.mWorldSpaceNormal.GetX(), m.mWorldSpaceNormal.GetY(), m.mWorldSpaceNormal.GetZ()};
            // Closing speed along the normal (a towards b) and the impulse that cancels it.
            const JPH::Vec3 rel = a.GetPointVelocity(p) - b.GetPointVelocity(p);
            const float closing = rel.Dot(m.mWorldSpaceNormal);
            const auto inv_mass = [](const JPH::Body& body) {
                return body.IsDynamic() ? body.GetMotionPropertiesUnchecked()->GetInverseMass() : 0.0f;
            };
            const float inv = inv_mass(a) + inv_mass(b);
            if (closing > 0.0f) {
                ev.speed = closing;
                ev.impulse = inv > 0.0f ? closing / inv : 0.0f;
            }
        }
        std::lock_guard lock(mutex_);
        events_.push_back(ev);
        triggers_[pair_key(a.GetID(), b.GetID())] = ev.trigger;
    }
    void OnContactRemoved(const JPH::SubShapeIDPair& pair) override {
        ContactEvent ev;
        ev.kind = ContactEvent::Kind::End;
        // Bodies are locked during this callback: use the no-lock interface (read only).
        ev.a = decode(bodies_->GetUserData(pair.GetBody1ID()));
        ev.b = decode(bodies_->GetUserData(pair.GetBody2ID()));
        std::lock_guard lock(mutex_);
        const auto key = pair_key(pair.GetBody1ID(), pair.GetBody2ID());
        if (auto it = triggers_.find(key); it != triggers_.end()) {
            ev.trigger = it->second;
            triggers_.erase(it);
        }
        if (!ev.a.is_null() && !ev.b.is_null()) events_.push_back(ev);
    }
    void drain(std::vector<ContactEvent>& out) {
        std::lock_guard lock(mutex_);
        out.insert(out.end(), events_.begin(), events_.end());
        events_.clear();
    }
    void reset() {
        std::lock_guard lock(mutex_);
        events_.clear();
        triggers_.clear();
    }

private:
    static std::uint64_t pair_key(JPH::BodyID a, JPH::BodyID b) {
        std::uint32_t x = a.GetIndexAndSequenceNumber(), y = b.GetIndexAndSequenceNumber();
        if (x > y) std::swap(x, y);
        return (static_cast<std::uint64_t>(x) << 32) | y;
    }
    const JPH::BodyInterface* bodies_;
    std::mutex mutex_;
    std::vector<ContactEvent> events_;
    std::unordered_map<std::uint64_t, bool> triggers_;
};

JPH::Vec3 to_jolt(math::Vec3 v) { return {v.x, v.y, v.z}; }
JPH::RVec3 to_jolt_r(math::Vec3 v) { return {v.x, v.y, v.z}; }
JPH::Quat to_jolt(math::Quat q) { return JPH::Quat(q.x, q.y, q.z, q.w).Normalized(); }
math::Vec3 from_jolt(JPH::Vec3Arg v) { return {v.GetX(), v.GetY(), v.GetZ()}; }
#ifdef JPH_DOUBLE_PRECISION
math::Vec3 from_jolt(JPH::RVec3Arg v) {
    return {static_cast<float>(v.GetX()), static_cast<float>(v.GetY()), static_cast<float>(v.GetZ())};
}
#endif
math::Quat from_jolt(JPH::QuatArg q) { return {q.GetX(), q.GetY(), q.GetZ(), q.GetW()}; }

// ---- the world ----------------------------------------------------------------------------------

class JoltWorld final : public World3D {
public:
    JoltWorld(const PhysicsSettings& s, CollisionMeshCache* meshes) : settings_(s), pairs_(s.layer_matrix), meshes_(meshes) {
        acquire_jolt();
        temp_ = std::make_unique<JPH::TempAllocatorImpl>(16u << 20);
        if (s.jobs)
            jobs_ = std::make_unique<GamutJobs>(*s.jobs, JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers);
        else
            jobs_ = std::make_unique<JPH::JobSystemSingleThreaded>(JPH::cMaxPhysicsJobs);
        system_ = std::make_unique<JPH::PhysicsSystem>();
        system_->Init(s.max_bodies, 0, s.max_body_pairs, s.max_contact_constraints, bp_layers_, obj_vs_bp_, pairs_);
        system_->SetGravity(to_jolt(s.gravity));
        contacts_ = std::make_unique<Contacts>(&system_->GetBodyInterfaceNoLock());
        system_->SetContactListener(contacts_.get());
        group_filter_ = new JointPairFilter();
    }
    ~JoltWorld() override {
        wait_for_shape_builds();
        clear();
        system_.reset();
        contacts_.reset();
        jobs_.reset();
        temp_.reset();
        release_jolt();
    }

    void sync(scene::Scene& scene, float dt) override {
        GAMUT_PROFILE_SCOPE("physics.sync3d");
        ++generation_;
        auto& bi = system_->GetBodyInterface();
        std::size_t added = 0;
        // Optional components are resolved once per archetype rather than looked up per body: with
        // a settled pile this loop is most of a sleeping step (ADR-1104).
        const auto sync_body = [&](Entity e, const ColliderComponent& col, const RigidBodyComponent* rb,
                                   const Pose& pose) {
            // Mesh and convex shapes keep the sign so mirrored instances collide mirrored.
            const math::Vec3 scale = uses_mesh(col) ? pose.scale : abs(pose.scale);
            std::shared_ptr<const CollisionMesh> mesh;
            if (uses_mesh(col)) {
                mesh = meshes_ ? meshes_->resolve(scene, e, col) : nullptr;
                if (!mesh) {
                    if (warned_mesh_.insert(e.bits()).second)
                        GAMUT_LOG_WARN("physics", "entity {}: {} collider has no geometry (set mesh_asset, add a MeshRenderer "
                                                   "with a model or primitive, or a procedural mesh); no body created",
                                        e.index, col.shape == ColliderComponent::Shape::Mesh ? "mesh" : "convex");
                    return; // a body built before (geometry removed) is destroyed below as unseen
                }
            }
            auto it = bodies_.find(e.bits());
            if (it != bodies_.end()) {
                Entry& b = it->second;
                const bool same = b.collider == col && b.has_rb == (rb != nullptr) && (!rb || b.rb == *rb) &&
                                  nearly_equal(b.scale, scale, 1e-4f) && b.mesh == mesh;
                if (!same) {
                    destroy(b);
                    bodies_.erase(it);
                    it = bodies_.end();
                }
            }
            if (it == bodies_.end()) {
                Entry b;
                b.mesh = mesh;
                if (!create(e, col, rb, pose, scale, b)) return;
                ++added;
                it = bodies_.emplace(e.bits(), b).first;
            }
            Entry& b = it->second;
            b.seen = generation_;
            // Gameplay moved the transform since our last write: teleport or drive it.
            if (b.motion == JPH::EMotionType::Kinematic) {
                if (!nearly_equal(pose.position, b.position) || !nearly_equal(pose.rotation, b.rotation) || b.moving) {
                    bi.MoveKinematic(b.id, to_jolt_r(pose.position), to_jolt(pose.rotation), std::max(dt, 1e-4f));
                    b.moving = !nearly_equal(pose.position, b.position) || !nearly_equal(pose.rotation, b.rotation);
                }
            } else if (!nearly_equal(pose.position, b.position) || !nearly_equal(pose.rotation, b.rotation)) {
                bi.SetPositionAndRotation(b.id, to_jolt_r(pose.position), to_jolt(pose.rotation),
                                          b.motion == JPH::EMotionType::Static ? JPH::EActivation::DontActivate
                                                                               : JPH::EActivation::Activate);
            }
            b.position = pose.position;
            b.rotation = pose.rotation;
        };
        scene.world().each_archetype<ColliderComponent>([&](ecs::Archetype& a) {
            if (a.column_data<CharacterControllerComponent>()) return; // the character owns the shape
            const ColliderComponent* colliders = a.column_data<ColliderComponent>();
            const DestructibleComponent* destructibles = a.column_data<DestructibleComponent>();
            const RigidBodyComponent* rbs = a.column_data<RigidBodyComponent>();
            const scene::Hierarchy* hierarchy = a.column_data<scene::Hierarchy>();
            const scene::Transform* transforms = a.column_data<scene::Transform>();
            const Entity* entities = a.entities().data();
            for (std::size_t r = 0, n = a.size(); r < n; ++r) {
                if (destructibles && destructibles[r].broken) continue; // fragments replace it
                const Pose pose = world_pose(scene, entities[r], hierarchy ? &hierarchy[r] : nullptr,
                                             transforms ? &transforms[r] : nullptr);
                sync_body(entities[r], colliders[r], rbs ? &rbs[r] : nullptr, pose);
            }
        });
        // Entities that lost their collider or were destroyed.
        for (auto it = bodies_.begin(); it != bodies_.end();) {
            if (it->second.seen != generation_) {
                destroy(it->second);
                it = bodies_.erase(it);
            } else {
                ++it;
            }
        }
        if (shape_cache_.size() > 64) prune_shape_cache();
        sync_heightfields(scene);
        if (added > 64) system_->OptimizeBroadPhase();
        sync_characters(scene);
        sync_joints(scene);
        sync_ragdolls(scene, dt);
        sync_vehicles(scene);
        sync_cloths(scene, dt);
    }

    void step(scene::Scene& scene, float dt, std::vector<ContactEvent>& events) override {
        sync(scene, dt);
        update_characters(dt);
        apply_buoyancy(scene, dt);
        apply_vehicle_inputs();
        drive_cloths(scene, dt);
        {
            GAMUT_PROFILE_SCOPE("physics.step3d");
            const auto t0 = std::chrono::steady_clock::now();
            const JPH::EPhysicsUpdateError err =
                system_->Update(dt, std::max(1, settings_.collision_steps), temp_.get(), jobs_.get());
            last_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (err != JPH::EPhysicsUpdateError::None && !warned_)
                GAMUT_LOG_WARN("physics", "Jolt update reported error flags {} (raise max_body_pairs/max_contact_constraints)",
                                static_cast<unsigned>(err)),
                    warned_ = true;
            ++steps_;
        }
        GAMUT_PROFILE_SCOPE("physics.writeback3d");
        // Update() has returned and nothing else touches the bodies now, so read them without
        // taking a body lock per body (ADR-1106): with a settled pile this loop is mostly IsActive.
        const auto& bi = system_->GetBodyInterfaceNoLock();
        for (auto& [key, b] : bodies_) {
            if (b.motion != JPH::EMotionType::Dynamic || !bi.IsActive(b.id)) continue;
            const Entity e{static_cast<std::uint32_t>(key), static_cast<std::uint32_t>(key >> 32)};
            if (!scene.world().alive(e)) continue;
            JPH::RVec3 p;
            JPH::Quat q;
            bi.GetPositionAndRotation(b.id, p, q);
            b.position = {static_cast<float>(p.GetX()), static_cast<float>(p.GetY()), static_cast<float>(p.GetZ())};
            b.rotation = from_jolt(q);
            write_world_pose(scene, e, b.position, b.rotation);
        }
        for (auto& [key, c] : chars_) {
            const Entity e{static_cast<std::uint32_t>(key), static_cast<std::uint32_t>(key >> 32)};
            if (!scene.world().alive(e)) continue;
            c.position = from_jolt(c.ch->GetPosition());
            write_world_pose(scene, e, c.position, world_pose(scene, e).rotation);
        }
        write_vehicle_wheels(scene);
        self_collide_cloths(dt);
        write_cloths(scene);
        read_ragdolls();
        check_joints(dt);
        write_broken_joints(scene);
        const std::size_t before = events.size();
        contacts_->drain(events);
        contacts_last_ = static_cast<std::uint32_t>(events.size() - before);
    }

    void clear() override {
        water_.clear();
        for (auto& [k, c] : cloths_) destroy_cloth(c);
        cloths_.clear();
        cloth_settings_.clear();
        for (auto& [k, v] : vehicles_) destroy_vehicle(v);
        vehicles_.clear();
        vehicle_inputs_.clear();
        warned_vehicle_.clear();
        for (auto& [k, r] : ragdolls_) destroy_ragdoll(r);
        ragdolls_.clear();
        ragdoll_bones_.clear();
        warned_ragdoll_.clear();
        for (auto& [k, j] : joints_) destroy_joint(j);
        joints_.clear();
        group_filter_->clear();
        for (auto& [k, c] : chars_) destroy_character(c);
        chars_.clear();
        for (auto& [k, b] : bodies_) destroy(b);
        bodies_.clear();
        for (auto& [k, f] : fields_) destroy_field(f);
        fields_.clear();
        if (contacts_) contacts_->reset();
        shape_cache_.clear();
        warned_mesh_.clear();
    }

    void invalidate_meshes() override {
        // Bodies compare their geometry pointer every sync: a reloaded mesh is a new pointer and
        // rebuilds them. Built shapes of geometry nobody holds any more are released here.
        prune_shape_cache();
        warned_mesh_.clear();
    }

    bool has_body(Entity e) const override {
        return bodies_.contains(e.bits()) || fields_.contains(e.bits()) || chars_.contains(e.bits()) || ragdoll_bones_.contains(e.bits());
    }

    std::optional<RaycastHit> raycast(math::Vec3 o, math::Vec3 d, float max, std::uint32_t mask,
                                      Entity ignore) const override {
        const float len = math::length(d);
        if (len <= 1e-8f || max <= 0) return std::nullopt;
        d = d * (1.0f / len);
        const JPH::RRayCast ray{to_jolt_r(o), to_jolt(d * max)};
        JPH::RayCastResult hit;
        const JPH::BodyID ignored = body_of(ignore);
        const auto as = (mask & kQueryAsIgnored) ? object_layer_of(ignored) : std::nullopt;
        const QueryLayerFilter lf = as ? QueryLayerFilter(mask, *as, settings_.layer_matrix) : QueryLayerFilter(mask);
        const QueryBodyFilter bf(ignored, ragdoll_ids(ignore));
        if (!system_->GetNarrowPhaseQuery().CastRay(ray, hit, {}, lf, bf)) return std::nullopt;
        RaycastHit out;
        const JPH::RVec3 p = ray.GetPointOnRay(hit.mFraction);
        out.point = {static_cast<float>(p.GetX()), static_cast<float>(p.GetY()), static_cast<float>(p.GetZ())};
        out.distance = hit.mFraction * max;
        JPH::BodyLockRead lock(system_->GetBodyLockInterface(), hit.mBodyID);
        if (lock.Succeeded()) {
            const JPH::Body& body = lock.GetBody();
            out.entity = decode(body.GetUserData());
            out.normal = from_jolt(body.GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, p));
        }
        return out;
    }

    // Every surface the ray enters, nearest first: back faces of triangles are skipped and a ray
    // starting inside a convex body reports it at distance 0 (Jolt's RayCastSettings defaults).
    std::vector<RaycastHit> raycast_all(math::Vec3 o, math::Vec3 d, float max, std::uint32_t mask,
                                        std::size_t max_hits) const override {
        std::vector<RaycastHit> out;
        const float len = math::length(d);
        if (len <= 1e-8f || max <= 0 || max_hits == 0) return out;
        d = d * (1.0f / len);
        const JPH::RRayCast ray{to_jolt_r(o), to_jolt(d * max)};
        JPH::AllHitCollisionCollector<JPH::CastRayCollector> collector;
        const QueryLayerFilter lf(mask);
        const QueryBodyFilter bf(JPH::BodyID{}); // skips sensors (triggers)
        system_->GetNarrowPhaseQuery().CastRay(ray, JPH::RayCastSettings{}, collector, {}, lf, bf);
        collector.Sort();
        for (const JPH::RayCastResult& hit : collector.mHits) {
            if (out.size() >= max_hits) break;
            RaycastHit h;
            const JPH::RVec3 p = ray.GetPointOnRay(hit.mFraction);
            h.point = {static_cast<float>(p.GetX()), static_cast<float>(p.GetY()), static_cast<float>(p.GetZ())};
            h.distance = hit.mFraction * max;
            JPH::BodyLockRead lock(system_->GetBodyLockInterface(), hit.mBodyID);
            if (!lock.Succeeded()) continue;
            const JPH::Body& body = lock.GetBody();
            h.entity = decode(body.GetUserData());
            h.normal = from_jolt(body.GetWorldSpaceSurfaceNormal(hit.mSubShapeID2, p));
            out.push_back(h);
        }
        return out;
    }

    std::vector<Entity> overlap_sphere(math::Vec3 c, float r, std::uint32_t mask) const override {
        if (r <= 0) return {};
        JPH::SphereShape sphere(r);
        sphere.SetEmbedded();
        return overlap(sphere, JPH::RMat44::sTranslation(to_jolt_r(c)), mask);
    }

    std::vector<Entity> overlap_box(math::Vec3 c, math::Vec3 h, math::Quat q, std::uint32_t mask) const override {
        h = abs(h);
        if (h.x <= 0 || h.y <= 0 || h.z <= 0) return {};
        JPH::BoxShape box(to_jolt(h), std::min({0.05f, h.x, h.y, h.z}));
        box.SetEmbedded();
        return overlap(box, JPH::RMat44::sRotationTranslation(to_jolt(q), to_jolt_r(c)), mask);
    }

    math::Vec3 linear_velocity(Entity e) const override {
        if (const auto c = chars_.find(e.bits()); c != chars_.end()) return from_jolt(c->second.ch->GetLinearVelocity());
        const JPH::BodyID id = body_of(e);
        return id.IsInvalid() ? math::Vec3{} : from_jolt(system_->GetBodyInterface().GetLinearVelocity(id));
    }
    void set_linear_velocity(Entity e, math::Vec3 v) override {
        if (auto c = chars_.find(e.bits()); c != chars_.end()) return c->second.ch->SetLinearVelocity(to_jolt(v));
        if (const JPH::BodyID id = dynamic_body(e); !id.IsInvalid())
            system_->GetBodyInterface().SetLinearVelocity(id, to_jolt(v));
    }
    math::Vec3 angular_velocity(Entity e) const override {
        const JPH::BodyID id = body_of(e);
        return id.IsInvalid() ? math::Vec3{} : from_jolt(system_->GetBodyInterface().GetAngularVelocity(id));
    }
    std::optional<BodyMassProperties> mass_properties(Entity e) const override {
        if (chars_.contains(e.bits())) return std::nullopt; // the inner body is not simulated
        const JPH::BodyID id = body_of(e);
        if (id.IsInvalid()) return std::nullopt;
        JPH::BodyLockRead lock(system_->GetBodyLockInterface(), id);
        if (!lock.Succeeded()) return std::nullopt;
        const JPH::Body& b = lock.GetBody();
        BodyMassProperties m;
        const JPH::Quat rot = b.GetRotation();
        m.center_of_mass = from_jolt(b.GetCenterOfMassPosition());
        m.local_center_of_mass = from_jolt(rot.Conjugated() * JPH::Vec3(b.GetCenterOfMassPosition() - b.GetPosition()));
        m.principal_axes = from_jolt(rot);
        if (b.IsDynamic()) {
            const JPH::MotionProperties* mp = b.GetMotionProperties();
            m.dynamic = true;
            m.mass = mp->GetInverseMass() > 0.0f ? 1.0f / mp->GetInverseMass() : 0.0f;
            const JPH::Vec3 inv = mp->GetInverseInertiaDiagonal();
            m.inertia = {inv.GetX() > 0.0f ? 1.0f / inv.GetX() : 0.0f, inv.GetY() > 0.0f ? 1.0f / inv.GetY() : 0.0f,
                         inv.GetZ() > 0.0f ? 1.0f / inv.GetZ() : 0.0f};
            m.principal_axes = from_jolt((rot * mp->GetInertiaRotation()).Normalized());
        }
        return m;
    }
    void set_angular_velocity(Entity e, math::Vec3 v) override {
        if (const JPH::BodyID id = dynamic_body(e); !id.IsInvalid())
            system_->GetBodyInterface().SetAngularVelocity(id, to_jolt(v));
    }
    void add_force(Entity e, math::Vec3 f) override {
        if (const JPH::BodyID id = dynamic_body(e); !id.IsInvalid()) system_->GetBodyInterface().AddForce(id, to_jolt(f));
    }
    void add_impulse(Entity e, math::Vec3 i) override {
        if (auto c = chars_.find(e.bits()); c != chars_.end()) {
            JPH::CharacterVirtual& ch = *c->second.ch;
            ch.SetLinearVelocity(ch.GetLinearVelocity() + to_jolt(i) / std::max(0.1f, c->second.comp.mass));
            return;
        }
        if (const JPH::BodyID id = dynamic_body(e); !id.IsInvalid())
            system_->GetBodyInterface().AddImpulse(id, to_jolt(i));
    }
    void add_torque(Entity e, math::Vec3 t) override {
        if (const JPH::BodyID id = dynamic_body(e); !id.IsInvalid())
            system_->GetBodyInterface().AddTorque(id, to_jolt(t));
    }
    void add_angular_impulse(Entity e, math::Vec3 i) override {
        if (const JPH::BodyID id = dynamic_body(e); !id.IsInvalid())
            system_->GetBodyInterface().AddAngularImpulse(id, to_jolt(i));
    }
    void move_character(Entity e, math::Vec3 v) override {
        if (auto c = chars_.find(e.bits()); c != chars_.end()) c->second.desired = {v.x, 0, v.z};
    }
    bool jump_character(Entity e, float speed) override {
        auto c = chars_.find(e.bits());
        if (c == chars_.end() || c->second.ch->GetGroundState() != JPH::CharacterBase::EGroundState::OnGround) return false;
        c->second.jump = std::max(0.0f, speed);
        return true;
    }
    void add_character_velocity(Entity e, math::Vec3 dv) override {
        if (!std::isfinite(dv.x) || !std::isfinite(dv.y) || !std::isfinite(dv.z)) return;
        if (auto c = chars_.find(e.bits()); c != chars_.end())
            c->second.ch->SetLinearVelocity(c->second.ch->GetLinearVelocity() + to_jolt(dv));
    }
    CharacterState character_state(Entity e) const override {
        CharacterState s;
        const auto c = chars_.find(e.bits());
        if (c == chars_.end()) return s;
        const JPH::CharacterVirtual& ch = *c->second.ch;
        s.valid = true;
        s.grounded = ch.GetGroundState() == JPH::CharacterBase::EGroundState::OnGround;
        s.on_steep_slope = ch.GetGroundState() == JPH::CharacterBase::EGroundState::OnSteepGround;
        if (ch.IsSupported()) {
            s.ground_normal = from_jolt(ch.GetGroundNormal());
            s.ground = decode(ch.GetGroundUserData());
        }
        s.velocity = from_jolt(ch.GetLinearVelocity());
        s.walk = from_jolt(c->second.desired);
        s.pending_jump = c->second.jump;
        s.height = c->second.height;
        s.radius = c->second.radius;
        return s;
    }
    JointState joint_state(Entity e) const override {
        JointState s;
        const auto it = joints_.find(e.bits());
        if (it == joints_.end()) return s;
        const Joint& j = it->second;
        s.valid = true;
        s.broken = j.broken;
        s.active = j.c != nullptr && !j.broken;
        s.force = j.force;
        if (!j.c) return s;
        switch (j.comp.type) {
        case JointComponent::Type::Hinge:
            s.angle = math::degrees(static_cast<const JPH::HingeConstraint*>(j.c.GetPtr())->GetCurrentAngle());
            break;
        case JointComponent::Type::Slider:
            s.position = static_cast<const JPH::SliderConstraint*>(j.c.GetPtr())->GetCurrentPosition();
            break;
        case JointComponent::Type::Distance: {
            const JPH::RVec3 p1 = j.c->GetBody1()->GetWorldTransform() * j.local1;
            const JPH::RVec3 p2 = j.c->GetBody2()->GetWorldTransform() * j.local2;
            s.position = static_cast<float>((p2 - p1).Length());
            break;
        }
        default: break;
        }
        return s;
    }
    void set_joint_motor(Entity e, bool enabled, float speed) override {
        auto it = joints_.find(e.bits());
        if (it == joints_.end()) return;
        it->second.comp.motor = enabled;
        it->second.comp.motor_speed = speed;
        apply_motor(it->second);
    }

    void set_gravity(math::Vec3 g) override { system_->SetGravity(to_jolt(g)); }
    math::Vec3 gravity() const override { return from_jolt(system_->GetGravity()); }
    void stats(PhysicsStats& out) const override {
        out.bodies_3d = system_->GetNumBodies();
        out.active_3d = system_->GetNumActiveBodies(JPH::EBodyType::RigidBody);
        out.steps += steps_;
        out.contacts_last_step += contacts_last_;
        out.last_step_ms += last_ms_;
        out.heightfield_builds += field_builds_;
        out.heightfield_updates += field_updates_;
        out.mesh_shapes_built += mesh_shapes_built_;
        for (const auto& kv : cloths_)
            if (!kv.second.id.IsInvalid()) {
                ++out.cloths;
                out.cloth_particles += static_cast<std::uint32_t>(kv.second.grid.rest.size());
            }
        for (const auto& kv : shape_cache_) out.mesh_shapes_pending += (kv.second.slots[0].build != nullptr) + (kv.second.slots[1].build != nullptr) + (kv.second.slots[2].build != nullptr);
    }

    void write_ragdolls(scene::Scene& scene) override {
        using Mode = RagdollComponent::Mode;
        for (auto& [key, r] : ragdolls_) {
            const Entity root{static_cast<std::uint32_t>(key), static_cast<std::uint32_t>(key >> 32)};
            if (!scene.world().alive(root)) continue;
            const std::size_t n = r.bones.size();
            // Capture the animated pose: a Transform that differs from what we wrote last was set by
            // animation (or gameplay) this frame; unchanged ones keep their previous target. The test is
            // exact: |dot| of a float unit quaternion with itself can round below any 1 - eps threshold
            // this tight, which used to recapture the lying pose as the animated target.
            const auto same = [](math::Vec3 a, math::Vec3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
            const auto same_q = [](math::Quat a, math::Quat b) { return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w; };
            for (RagdollBody& b : r.bones) {
                const auto* t = scene.world().get<scene::Transform>(b.entity);
                if (!t) continue;
                if (!r.wrote || !same(t->position, b.written_pos) || !same_q(t->rotation, b.written_rot)) {
                    b.target_pos = t->position;
                    b.target_rot = t->rotation;
                }
            }
            r.has_target = true;
            if (!r.get_up_from.empty()) {
                if (r.get_up_from.size() != n) {
                    r.get_up_from.clear();
                    r.wrote = false;
                    continue;
                }
                const bool done = r.get_up_elapsed >= r.get_up_duration;
                // Smoothstep weight: no velocity jump at either end of the blend.
                for (std::size_t i = 0; i < n; ++i) {
                    RagdollBody& b = r.bones[i];
                    auto* t = scene.world().get<scene::Transform>(b.entity);
                    if (!t) continue;
                    const auto [p, q] = drive_target(r, i);
                    t->position = p;
                    t->rotation = q;
                    b.written_pos = t->position;
                    b.written_rot = t->rotation;
                }
                r.wrote = !done;
                if (done) r.get_up_from.clear(); // final frame written exactly; the animation owns the bones again
                continue;
            }
            const bool show = (r.comp.mode == Mode::Powered || r.comp.mode == Mode::Passive) && r.has_sim;
            if (!show) {
                r.wrote = false;
                continue;
            }
            const float blend = std::clamp(r.comp.blend, 0.0f, 1.0f);
            std::vector<math::Mat4> sim(n);
            for (std::size_t i = 0; i < n; ++i) sim[i] = math::Mat4::trs(r.bones[i].sim_pos, r.bones[i].sim_rot, r.bones[i].world_scale);
            for (std::size_t i = 0; i < n; ++i) {
                RagdollBody& b = r.bones[i];
                auto* t = scene.world().get<scene::Transform>(b.entity);
                if (!t) continue;
                const math::Mat4 local = math::inverse(parent_world(scene, r, i, sim)) * sim[i];
                math::Vec3 lp, ls;
                math::Quat lq;
                math::decompose(local, lp, lq, ls);
                lq = math::normalize(lq);
                t->position = math::lerp(b.target_pos, lp, blend);
                t->rotation = math::normalize(math::slerp(b.target_rot, lq, blend));
                b.written_pos = t->position;
                b.written_rot = t->rotation;
            }
            r.wrote = true;
        }
    }

    RagdollState ragdoll_state(Entity root) const override {
        RagdollState s;
        const auto it = ragdolls_.find(root.bits());
        if (it == ragdolls_.end() || !it->second.ragdoll) return s;
        const RagdollEntry& r = it->second;
        const auto& bi = system_->GetBodyInterface();
        s.valid = true;
        s.mode = r.comp.mode;
        s.bodies = static_cast<std::uint32_t>(r.bones.size());
        s.pose_error = r.pose_error;
        s.getting_up = !r.get_up_from.empty();
        if (s.getting_up) s.get_up_progress = std::clamp(r.get_up_elapsed / std::max(r.get_up_duration, 1e-4f), 0.0f, 1.0f);
        float mass = 0;
        for (const RagdollBody& b : r.bones) {
            s.awake = s.awake || bi.IsActive(b.id);
            s.center_of_mass = s.center_of_mass + b.sim_pos * b.mass;
            s.velocity = s.velocity + from_jolt(bi.GetLinearVelocity(b.id)) * b.mass;
            mass += b.mass;
        }
        if (mass > 0) {
            s.center_of_mass = s.center_of_mass * (1.0f / mass);
            s.velocity = s.velocity * (1.0f / mass);
        }
        return s;
    }

    bool ragdoll_bones(Entity root, std::vector<RagdollBoneState>& out) const override {
        out.clear();
        const auto it = ragdolls_.find(root.bits());
        if (it == ragdolls_.end() || !it->second.ragdoll) return false;
        const RagdollEntry& r = it->second;
        const auto& bi = system_->GetBodyInterface();
        out.reserve(r.bones.size());
        for (const RagdollBody& b : r.bones) {
            RagdollBoneState s;
            s.bone = b.entity;
            s.parent = b.anchor;
            JPH::RVec3 p;
            JPH::Quat q;
            bi.GetPositionAndRotation(b.id, p, q);
            s.pivot = {static_cast<float>(p.GetX()), static_cast<float>(p.GetY()), static_cast<float>(p.GetZ())};
            s.rotation = math::normalize(from_jolt(q));
            s.center_of_mass = from_jolt(JPH::Vec3(bi.GetCenterOfMassPosition(b.id)));
            s.velocity = from_jolt(bi.GetLinearVelocity(b.id));
            s.angular_velocity = from_jolt(bi.GetAngularVelocity(b.id));
            s.mass = b.mass;
            s.axis = s.rotation.rotate(b.local_dir);
            s.length = b.length;
            s.radius = std::max(0.005f, b.comp.radius);
            s.behind = std::max(0.0f, b.comp.behind);
            s.drive_inertia = b.drive_inertia;
            s.drive = b.drive;
            s.target_relative = b.target_rel;
            out.push_back(s);
        }
        return true;
    }

    bool set_ragdoll_bone_drive(Entity root, std::size_t bone, const RagdollBoneDrive& drive) override {
        const auto it = ragdolls_.find(root.bits());
        if (it == ragdolls_.end() || bone >= it->second.bones.size()) return false;
        RagdollBoneDrive d = drive;
        d.offset = finite(d.offset) ? math::normalize(d.offset) : math::Quat{};
        if (!std::isfinite(d.stiffness)) d.stiffness = 1.0f;
        if (!std::isfinite(d.strength)) d.strength = 1.0f;
        if (!std::isfinite(d.gravity)) d.gravity = 1.0f;
        it->second.bones[bone].drive = d;
        return true;
    }

    bool add_ragdoll_joint_torque(Entity root, std::size_t bone, math::Vec3 torque) override {
        const auto it = ragdolls_.find(root.bits());
        if (it == ragdolls_.end() || !it->second.ragdoll || bone >= it->second.bones.size()) return false;
        const RagdollBody& b = it->second.bones[bone];
        if (b.anchor < 0 || !std::isfinite(torque.x) || !std::isfinite(torque.y) || !std::isfinite(torque.z)) return false;
        auto& bi = system_->GetBodyInterface();
        bi.AddTorque(b.id, to_jolt(torque));
        bi.AddTorque(it->second.bones[static_cast<std::size_t>(b.anchor)].id, to_jolt(torque * -1.0f));
        bi.ActivateBody(b.id);
        return true;
    }

    Entity ragdoll_of(Entity bone) const override {
        const auto it = ragdoll_bones_.find(bone.bits());
        if (it == ragdoll_bones_.end()) return {};
        const std::uint64_t k = it->second.first;
        return Entity{static_cast<std::uint32_t>(k), static_cast<std::uint32_t>(k >> 32)};
    }

    RagdollGetUp begin_get_up(scene::Scene& scene, Entity root, float blend_seconds) override {
        using Mode = RagdollComponent::Mode;
        RagdollGetUp out;
        const auto it = ragdolls_.find(root.bits());
        auto* comp = scene.world().get<RagdollComponent>(root);
        auto* root_t = scene.world().get<scene::Transform>(root);
        if (it == ragdolls_.end() || !it->second.ragdoll || !comp || !root_t) {
            out.reason = "the entity has no simulated ragdoll";
            return out;
        }
        RagdollEntry& r = it->second;
        if ((r.comp.mode != Mode::Passive && r.comp.mode != Mode::Powered) || !r.has_sim || !r.has_target) {
            out.reason = "the ragdoll is not simulating (mode must be passive or powered after a step)";
            return out;
        }
        const std::size_t n = r.bones.size();
        std::size_t hips = n;
        for (std::size_t i = 0; i < n; ++i)
            if (r.bones[i].anchor < 0) {
                hips = i;
                break;
            }
        if (hips == n) {
            out.reason = "the ragdoll has no root bone";
            return out;
        }
        // Animated (target) world pose of the hips under the current root, and the simulated one.
        std::vector<math::Mat4> target_world(n);
        for (std::size_t i = 0; i < n; ++i) {
            const auto* t = scene.world().get<scene::Transform>(r.bones[i].entity);
            const math::Vec3 scale = t ? t->scale : math::Vec3{1, 1, 1};
            target_world[i] = parent_world(scene, r, i, target_world) * math::Mat4::trs(r.bones[i].target_pos, r.bones[i].target_rot, scale);
        }
        const math::Mat4 root_world = scene.world_matrix(root);
        math::Vec3 rp, rs, hp, hs;
        math::Quat rq, hq;
        math::decompose(root_world, rp, rq, rs);
        math::decompose(target_world[hips], hp, hq, hs);
        const float hips_height = math::dot(hp - rp, rq.rotate({0, 1, 0})); // hips above the feet when standing
        const RagdollBody& h = r.bones[hips];
        // Rotation taking the standing hips to the lying ones carries the body's front and up.
        const math::Quat delta = math::normalize(h.sim_rot * math::normalize(hq).conjugate());
        const math::Vec3 front_local = math::length(r.comp.front) > 1e-6f ? math::normalize(r.comp.front) : math::Vec3{0, 0, -1};
        const math::Vec3 front = delta.rotate(rq.rotate(front_local));
        const math::Vec3 spine = delta.rotate(rq.rotate({0, 1, 0}));
        out.face_up = front.y > 0.0f;
        // Face up the character sits up towards its feet; face down it pushes up towards its head.
        math::Vec3 heading{spine.x, 0, spine.z};
        if (out.face_up) heading = heading * -1.0f;
        if (math::length(heading) < 1e-3f) heading = {front.x, 0, front.z}; // lying curled up: keep the front
        if (math::length(heading) < 1e-3f) heading = rq.rotate(front_local);
        heading.y = 0;
        heading = math::length(heading) > 1e-6f ? math::normalize(heading) : math::Vec3{0, 0, -1};
        const float yaw = std::atan2(heading.x, heading.z) - std::atan2(front_local.x, front_local.z);
        out.rotation = math::Quat::axis_angle({0, 1, 0}, yaw);
        // Ground under the hips (the ragdoll and the root's own bodies are ignored).
        const math::Vec3 up{0, 1, 0};
        const math::Vec3 from = h.sim_pos + up * 0.5f;
        if (const auto hit = raycast(from, {0, -1, 0}, 0.5f + std::max(hips_height, 0.1f) * 3.0f, r.comp.mask, root)) out.position = hit->point;
        else out.position = h.sim_pos - up * std::max(hips_height, 0.0f);
        // Snapshot the lying pose (world), move the root, then express the snapshot in local space
        // under the moved root so the first blended frame shows exactly the lying ragdoll.
        std::vector<math::Mat4> lying(n);
        for (std::size_t i = 0; i < n; ++i) lying[i] = math::Mat4::trs(r.bones[i].sim_pos, r.bones[i].sim_rot, r.bones[i].world_scale);
        const Entity parent = scene.parent(root);
        const math::Mat4 parent_inv = parent.is_null() ? math::Mat4::identity() : math::inverse(scene.world_matrix(parent));
        math::Vec3 lp, ls;
        math::Quat lq;
        math::decompose(parent_inv * math::Mat4::trs(out.position, out.rotation, rs), lp, lq, ls);
        root_t->position = lp;
        root_t->rotation = math::normalize(lq);
        r.get_up_from.assign(n, {});
        for (std::size_t i = 0; i < n; ++i) {
            const math::Mat4 local = math::inverse(parent_world(scene, r, i, lying)) * lying[i];
            math::Vec3 p, s;
            math::Quat q;
            math::decompose(local, p, q, s);
            r.get_up_from[i] = {p, math::normalize(q)};
        }
        r.get_up_elapsed = 0;
        r.get_up_duration = std::max(blend_seconds, 0.0f);
        comp->mode = Mode::Kinematic;
        r.comp.mode = Mode::Kinematic;
        out.started = true;
        return out;
    }

    WaterContact water_contact(Entity e) const override {
        const auto it = water_.find(e.bits());
        return it == water_.end() ? WaterContact{} : it->second;
    }

private:
    // Buoyancy (ADR-0095): each dynamic body inside a water volume gets Jolt's exact submerged
    // volume of its shape against the wave plane at its centre (height and normal from the same
    // Gerstner sum the renderer draws). Fluid density is physical: Jolt's buoyancy factor is
    // density_fluid / density_body = density * volume / mass. Entering and leaving the water
    // emit gameplay events ("water_entered" / "water_exited", target = the body, sender = the water).
    //
    // Jolt's submerged volume is exact for spheres, boxes and hulls but takes the bounding box of
    // capsules and cylinders, so those (and ragdoll bones, mostly capsules) use a cached grid of
    // cells inside the shape instead (ADR-1341): Jolt's exact volume shared out over the cells,
    // each cell counted by how far it is under the plane across its width, so the force stays
    // smooth as a body bobs.
    struct FloatSamples {
        JPH::RefConst<JPH::Shape> shape;
        std::vector<JPH::Vec3> points; // cell centres relative to the centre of mass
        JPH::Vec3 cell{JPH::Vec3::sZero()};
        float volume{0};
        std::uint64_t seen{0};
    };
    std::unordered_map<std::uint64_t, FloatSamples> float_samples_;
    std::uint64_t float_frame_{0};

    static bool needs_float_samples(const JPH::Shape* shape) {
        while (shape && shape->GetType() == JPH::EShapeType::Decorated)
            shape = static_cast<const JPH::DecoratedShape*>(shape)->GetInnerShape();
        if (!shape) return false;
        const JPH::EShapeSubType t = shape->GetSubType();
        return t == JPH::EShapeSubType::Capsule || t == JPH::EShapeSubType::TaperedCapsule || t == JPH::EShapeSubType::Cylinder;
    }

    static constexpr int kFloatCells = 16; // per axis of the local bounds

    static void build_float_samples(FloatSamples& fs, const JPH::Shape* shape) {
        fs.shape = shape;
        fs.points.clear();
        const JPH::AABox bounds = shape->GetLocalBounds();
        fs.cell = bounds.GetSize() / static_cast<float>(kFloatCells);
        for (int x = 0; x < kFloatCells; ++x)
            for (int y = 0; y < kFloatCells; ++y)
                for (int z = 0; z < kFloatCells; ++z) {
                    const JPH::Vec3 p = bounds.mMin + fs.cell * JPH::Vec3(x + 0.5f, y + 0.5f, z + 0.5f);
                    JPH::AnyHitCollisionCollector<JPH::CollidePointCollector> hit;
                    shape->CollidePoint(p, JPH::SubShapeIDCreator(), hit);
                    if (hit.HadHit()) fs.points.push_back(p);
                }
        fs.volume = shape->GetVolume();
    }

    // Total and submerged volume and the centre of buoyancy relative to the centre of mass, like
    // Body::GetSubmergedVolume.
    static void sampled_submerged_volume(const FloatSamples& fs, const JPH::Body& body, JPH::RVec3Arg surface_point,
                                         JPH::Vec3Arg normal, float& total, float& submerged, JPH::Vec3& center) {
        total = fs.volume;
        submerged = 0;
        center = JPH::Vec3::sZero();
        if (fs.points.empty() || !(fs.volume > 0)) return;
        const JPH::Quat rot = body.GetRotation();
        const JPH::Vec3 n_local = rot.Conjugated() * normal;
        const float d0 = JPH::Vec3(body.GetCenterOfMassPosition() - surface_point).Dot(normal);
        const float width = std::max(std::abs(n_local.GetX()) * fs.cell.GetX() + std::abs(n_local.GetY()) * fs.cell.GetY() +
                                         std::abs(n_local.GetZ()) * fs.cell.GetZ(),
                                     1e-6f);
        const float w = fs.volume / static_cast<float>(fs.points.size());
        JPH::Vec3 sum = JPH::Vec3::sZero();
        for (const JPH::Vec3& p : fs.points) {
            const float f = std::clamp(0.5f - (d0 + p.Dot(n_local)) / width, 0.0f, 1.0f);
            if (f <= 0) continue;
            submerged += w * f;
            sum += p * (w * f);
        }
        if (submerged > 0) center = rot * (sum / submerged);
    }

    void apply_buoyancy(scene::Scene& scene, float dt) {
        std::unordered_map<std::uint64_t, WaterContact> now;
        const std::vector<gameplay::WaterVolume> volumes = gameplay::water_volumes(scene);
        ++float_frame_;
        if (!volumes.empty() && dt > 0) {
            auto& bi = system_->GetBodyInterface();
            const JPH::Vec3 gravity = system_->GetGravity();
            std::vector<JPH::BodyID> wake;
            // Dynamic bodies, then the bones of simulated ragdolls (ADR-1341).
            std::vector<std::pair<std::uint64_t, JPH::BodyID>> floaters;
            for (const auto& [key, b] : bodies_)
                if (b.motion == JPH::EMotionType::Dynamic) floaters.emplace_back(key, b.id);
            for (const auto& [root, r] : ragdolls_) {
                if (!r.ragdoll) continue;
                for (const RagdollBody& bone : r.bones)
                    if (!bone.id.IsInvalid() && bi.IsAdded(bone.id) && bi.GetMotionType(bone.id) == JPH::EMotionType::Dynamic)
                        floaters.emplace_back(bone.entity.bits(), bone.id);
            }
            for (const auto& [key, body_id] : floaters) {
                const JPH::AABox box = bi.GetTransformedShape(body_id).GetWorldSpaceBounds();
                const JPH::Vec3 c = box.GetCenter();
                const gameplay::WaterVolume* vol = nullptr;
                for (const auto& v : volumes)
                    if (gameplay::volume_contains(v, {c.GetX(), c.GetZ()}) &&
                        box.mMin.GetY() < v.center.y + v.max_height) {
                        vol = &v;
                        break;
                    }
                if (!vol) continue;
                const JPH::Vec3 half = box.GetExtent();
                // The plane fitted over the body's footprint (ADR-1346) drives the forces; the
                // contact reports the exact surface height at the body's centre.
                float centre_height = 0;
                const gameplay::WaveSample ws =
                    gameplay::sample_volume_plane(*vol, {c.GetX(), c.GetZ()}, {half.GetX(), half.GetZ()}, &centre_height);
                const float surface = vol->center.y + ws.height;
                const float rise = (std::abs(ws.normal.x) * half.GetX() + std::abs(ws.normal.z) * half.GetZ()) / std::max(ws.normal.y, 1e-3f);
                if (box.mMin.GetY() >= surface + rise) continue;
                JPH::BodyLockWrite lock(system_->GetBodyLockInterface(), body_id);
                if (!lock.Succeeded()) continue;
                JPH::Body& body = lock.GetBody();
                const float inv_mass = body.GetMotionProperties()->GetInverseMass();
                float total = 0, submerged = 0;
                JPH::Vec3 center_of_buoyancy;
                const JPH::RVec3 surface_point(c.GetX(), surface, c.GetZ());
                if (needs_float_samples(body.GetShape())) {
                    FloatSamples& fs = float_samples_[key];
                    if (fs.shape.GetPtr() != body.GetShape()) build_float_samples(fs, body.GetShape());
                    fs.seen = float_frame_;
                    sampled_submerged_volume(fs, body, surface_point, to_jolt(ws.normal), total, submerged, center_of_buoyancy);
                } else {
                    body.GetSubmergedVolume(surface_point, to_jolt(ws.normal), total, submerged, center_of_buoyancy);
                }
                if (!(submerged > 0) || !(total > 0) || !(inv_mass > 0)) continue;
                const gameplay::WaterComponent& w = *vol->water;
                const float buoyancy = std::max(w.density, 0.0f) * total * inv_mass;
                const JPH::Vec3 flow(w.current.x, 0, w.current.y);
                body.ApplyBuoyancyImpulse(total, submerged, center_of_buoyancy, buoyancy, std::max(w.linear_drag, 0.0f),
                                          std::max(w.angular_drag, 0.0f), flow, gravity, dt);
                // Jolt's drag is quadratic and vanishes for slow bobbing; real floaters lose that
                // energy by radiating waves, which is linear in velocity relative to the fluid.
                const float fraction = std::clamp(submerged / total, 0.0f, 1.0f);
                if (const float damp = (std::isfinite(w.damping) ? std::max(w.damping, 0.0f) : 0.0f) * fraction; damp > 0) {
                    const float keep = std::exp(-damp * dt);
                    JPH::MotionProperties* mp = body.GetMotionProperties();
                    mp->SetLinearVelocityClamped(flow + (mp->GetLinearVelocity() - flow) * keep);
                    mp->SetAngularVelocityClamped(mp->GetAngularVelocity() * keep);
                }
                if (!body.IsActive()) wake.push_back(body_id);
                WaterContact wc;
                wc.water = vol->entity;
                wc.submerged = fraction;
                wc.surface = vol->center.y + centre_height;
                wc.speed = body.GetLinearVelocity().Length();
                now[key] = wc;
            }
            for (const JPH::BodyID id : wake) bi.ActivateBody(id);
        }
        std::erase_if(float_samples_, [&](const auto& kv) { return float_frame_ - kv.second.seen > 600; }); // out of the water for 10 s at 60 Hz
        // Enter/exit events in entity order (deterministic).
        std::vector<std::uint64_t> entered, exited;
        for (const auto& [k, wc] : now)
            if (!water_.contains(k)) entered.push_back(k);
        for (const auto& [k, wc] : water_)
            if (!now.contains(k)) exited.push_back(k);
        auto by_index = [](std::uint64_t a, std::uint64_t b) { return static_cast<std::uint32_t>(a) < static_cast<std::uint32_t>(b); };
        std::sort(entered.begin(), entered.end(), by_index);
        std::sort(exited.begin(), exited.end(), by_index);
        auto emit = [&](const char* name, std::uint64_t k, const WaterContact& wc) {
            const Entity e{static_cast<std::uint32_t>(k), static_cast<std::uint32_t>(k >> 32)};
            if (!scene.world().alive(e)) return;
            json::Value p = json::Value::object();
            p.set("speed", wc.speed);
            p.set("surface", wc.surface);
            gameplay::emit_event(scene, name, std::move(p), wc.water, e);
        };
        const auto old = std::move(water_);
        water_ = std::move(now);
        for (const std::uint64_t k : entered) emit("water_entered", k, water_.at(k));
        for (const std::uint64_t k : exited) emit("water_exited", k, old.at(k));
    }

    std::unordered_map<std::uint64_t, WaterContact> water_;

    struct Entry {
        JPH::BodyID id;
        JPH::EMotionType motion{JPH::EMotionType::Static};
        ColliderComponent collider;
        RigidBodyComponent rb;
        bool has_rb{false};
        math::Vec3 scale{1, 1, 1};
        math::Vec3 position;
        math::Quat rotation;
        std::uint64_t seen{0};
        bool moving{false};
        JPH::CollisionGroup::GroupID group{JPH::CollisionGroup::cInvalidGroup};
        std::shared_ptr<const CollisionMesh> mesh; // convex/mesh colliders
    };

    // A hull or triangle mesh being built on the job system; the job owns a reference.
    struct ShapeBuild {
        jobs::Counter counter;
        JPH::Shape::ShapeResult result;
    };
    // Unscaled Jolt shapes built from one CollisionMesh, shared by every body using it.
    struct MeshShapes {
        std::weak_ptr<const CollisionMesh> source;
        struct Slot {
            JPH::ShapeRefC shape;
            bool failed{false};
            std::shared_ptr<ShapeBuild> build; // in flight
            std::uint32_t hulls{0};            // Decomposed: piece budget the slot was built with
        };
        Slot slots[3]; // indexed by MeshKind
        [[nodiscard]] bool building() const { return slots[0].build || slots[1].build || slots[2].build; }
    };

    struct Character {
        JPH::Ref<JPH::CharacterVirtual> ch;
        CharacterControllerComponent comp;
        math::Vec3 position;    // feet, world space, as last written to the Transform
        JPH::Vec3 desired{JPH::Vec3::sZero()};
        float jump{0};
        float height{0}; // live capsule height (ADR-1370)
        float radius{0}; // live capsule radius (ADR-1382)
        std::uint64_t seen{0};
    };

    struct Joint {
        JPH::Ref<JPH::TwoBodyConstraint> c;
        JointComponent comp;
        JPH::BodyID a, b;       // b invalid = world
        std::uint64_t pair{0};  // JointPairFilter key, 0 = none
        JPH::Vec3 local1{JPH::Vec3::sZero()}, local2{JPH::Vec3::sZero()}; // distance anchors in body space
        bool broken{false};
        bool write_broken{false}; // broke this step: copy it into the component (ADR-1301)
        float force{0};
        std::uint64_t seen{0};
    };

    // The object layer (layer index and collider mask) of a body, for queries made as it (ADR-2691).
    std::optional<JPH::ObjectLayer> object_layer_of(JPH::BodyID id) const {
        if (id.IsInvalid()) return std::nullopt;
        JPH::BodyLockRead lock(system_->GetBodyLockInterface(), id);
        if (!lock.Succeeded()) return std::nullopt;
        return lock.GetBody().GetObjectLayer();
    }

    JPH::BodyID body_of(Entity e) const {
        if (const auto c = chars_.find(e.bits()); c != chars_.end()) return c->second.ch->GetInnerBodyID();
        const auto it = bodies_.find(e.bits());
        if (it != bodies_.end()) return it->second.id;
        return ragdoll_body(e);
    }
    const JPH::Array<JPH::BodyID>* ragdoll_ids(Entity root) const {
        const auto r = ragdolls_.find(root.bits());
        return r == ragdolls_.end() || !r->second.ragdoll ? nullptr : &r->second.ragdoll->GetBodyIDs();
    }
    JPH::BodyID ragdoll_body(Entity e) const {
        const auto b = ragdoll_bones_.find(e.bits());
        if (b == ragdoll_bones_.end()) return {};
        const auto r = ragdolls_.find(b->second.first);
        return r == ragdolls_.end() ? JPH::BodyID() : r->second.bones[b->second.second].id;
    }
    JPH::BodyID dynamic_body(Entity e) const {
        const auto it = bodies_.find(e.bits());
        if (it == bodies_.end()) {
            const JPH::BodyID id = ragdoll_body(e);
            return !id.IsInvalid() && system_->GetBodyInterface().GetMotionType(id) == JPH::EMotionType::Dynamic ? id : JPH::BodyID();
        }
        return it->second.motion != JPH::EMotionType::Dynamic ? JPH::BodyID() : it->second.id;
    }

    static bool uses_mesh(const ColliderComponent& c) {
        return c.shape == ColliderComponent::Shape::Convex || c.shape == ColliderComponent::Shape::Mesh;
    }

    void prune_shape_cache() {
        // Entries with a build in flight stay until it finishes (the job holds the mesh alive).
        std::erase_if(shape_cache_, [](const auto& kv) {
            return kv.second.source.expired() && !kv.second.building();
        });
    }

    // Every build ever submitted and not yet seen finished, including ones whose cache entry was
    // replaced or cleared: Jolt must stay initialised until they return.
    void wait_for_shape_builds() {
        if (!settings_.jobs) return;
        for (const auto& b : in_flight_) settings_.jobs->wait(b->counter);
        in_flight_.clear();
    }

    enum MeshKind : std::uint8_t { kHull = 0, kTriangles = 1, kDecomposed = 2 };

    static JPH::Shape::ShapeResult build_hull(std::vector<math::Vec3> pts) {
        // Duplicate positions (UV/normal seams) make the hull builder slower without changing it.
        std::sort(pts.begin(), pts.end(), [](math::Vec3 a, math::Vec3 b) {
            return a.x != b.x ? a.x < b.x : a.y != b.y ? a.y < b.y : a.z < b.z;
        });
        pts.erase(std::unique(pts.begin(), pts.end(), [](math::Vec3 a, math::Vec3 b) { return a.x == b.x && a.y == b.y && a.z == b.z; }),
                  pts.end());
        JPH::Array<JPH::Vec3> jp;
        jp.reserve(pts.size());
        for (const math::Vec3& p : pts) jp.push_back(to_jolt(p));
        JPH::ConvexHullShapeSettings hs(jp);
        return hs.Create();
    }

    // Builds a convex hull, triangle mesh or compound of decomposed hulls (ADR-0705); thread-safe
    // (reads only `mesh`).
    static JPH::Shape::ShapeResult build_mesh_shape(const CollisionMesh& mesh, MeshKind kind, std::uint32_t hulls,
                                                    const std::filesystem::path& cache_dir) {
        JPH::Shape::ShapeResult res;
        if (kind == kTriangles) {
            JPH::VertexList verts;
            verts.reserve(mesh.positions.size());
            for (const math::Vec3& p : mesh.positions) verts.push_back(JPH::Float3(p.x, p.y, p.z));
            JPH::IndexedTriangleList tris;
            tris.reserve(mesh.indices.size() / 3);
            for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3)
                tris.push_back(JPH::IndexedTriangle(mesh.indices[i], mesh.indices[i + 1], mesh.indices[i + 2]));
            JPH::MeshShapeSettings ms(std::move(verts), std::move(tris));
            res = ms.Create();
        } else if (kind == kDecomposed) {
            ConvexDecompositionSettings ds;
            ds.max_hulls = hulls;
            auto pieces = decompose_convex_cached(mesh, ds, cache_dir);
            if (!pieces) {
                // Fall back to the single hull so the body still exists.
                GAMUT_LOG_WARN("physics", "{}; using the convex hull", pieces.error().message);
                return build_hull(mesh.positions);
            }
            if ((*pieces)->size() == 1) return build_hull((*pieces)->front());
            JPH::StaticCompoundShapeSettings cs;
            for (const auto& piece : **pieces) {
                JPH::Shape::ShapeResult h = build_hull(piece);
                if (h.IsValid()) cs.AddShape(JPH::Vec3::sZero(), JPH::Quat::sIdentity(), h.Get());
            }
            if (cs.mSubShapes.empty()) return build_hull(mesh.positions);
            res = cs.Create();
        } else {
            res = build_hull(mesh.positions);
        }
        return res;
    }

    // Shape of `kind` for `mesh`, built once and cached. Large meshes (and every decomposition,
    // which costs tenths of a second) build on the job system: null is returned (no body yet) until a
    // later sync finds the build finished, so the body appears without stalling the frame that
    // first saw the mesh.
    JPH::ShapeRefC mesh_shape(const std::shared_ptr<const CollisionMesh>& mesh, MeshKind kind, std::uint32_t hulls = 0) {
        MeshShapes& m = shape_cache_[mesh.get()];
        if (m.source.lock() != mesh) {
            // Address reused by a new mesh: an old in-flight build keeps its own mesh alive and
            // finishes into a result nobody reads.
            m = MeshShapes{};
            m.source = mesh;
        }
        MeshShapes::Slot& slot = m.slots[kind];
        if (kind == kDecomposed && slot.hulls != hulls) slot = MeshShapes::Slot{{}, false, {}, hulls};
        if (slot.shape || slot.failed) return slot.shape;
        JPH::Shape::ShapeResult res;
        const bool async = settings_.jobs && (kind == kDecomposed ? settings_.async_mesh_triangles > 0
                                                                  : settings_.async_mesh_triangles > 0 &&
                                                                        mesh->indices.size() / 3 > settings_.async_mesh_triangles);
        if (slot.build) {
            if (!slot.build->counter.done()) return {};
            res = slot.build->result;
            slot.build.reset();
        } else if (async) {
            std::erase_if(in_flight_, [](const auto& b) { return b->counter.done(); });
            slot.build = std::make_shared<ShapeBuild>();
            in_flight_.push_back(slot.build);
            settings_.jobs->submit([b = slot.build, mesh, kind, hulls, dir = settings_.decomposition_cache] {
                                       b->result = build_mesh_shape(*mesh, kind, hulls, dir);
                                   },
                                   &slot.build->counter, jobs::Priority::Background);
            return {};
        } else {
            res = build_mesh_shape(*mesh, kind, hulls, settings_.decomposition_cache);
        }
        if (!res.IsValid()) {
            slot.failed = true;
            GAMUT_LOG_WARN("physics", "cannot build a {} collision shape from {} vertices / {} triangles: {}",
                            kind == kTriangles ? "mesh" : kind == kDecomposed ? "decomposed convex" : "convex",
                            mesh->positions.size(), mesh->indices.size() / 3,
                            res.HasError() ? res.GetError().c_str() : "unknown error");
            return {};
        }
        slot.shape = res.Get();
        ++mesh_shapes_built_;
        return slot.shape;
    }

    JPH::ShapeRefC make_shape(const ColliderComponent& c, math::Vec3 s, const Entry& entry, bool dynamic) {
        JPH::ShapeRefC shape;
        const float rs = std::max(s.x, s.z);
        switch (c.shape) {
        case ColliderComponent::Shape::Box: {
            const math::Vec3 h{std::max(1e-3f, c.size.x * s.x * 0.5f), std::max(1e-3f, c.size.y * s.y * 0.5f),
                               std::max(1e-3f, c.size.z * s.z * 0.5f)};
            const float cr = std::min({0.05f, h.x * 0.5f, h.y * 0.5f, h.z * 0.5f});
            shape = new JPH::BoxShape(to_jolt(h), cr);
            break;
        }
        case ColliderComponent::Shape::Sphere:
            shape = new JPH::SphereShape(std::max(1e-3f, c.radius * std::max({s.x, s.y, s.z})));
            break;
        case ColliderComponent::Shape::Capsule: {
            const float r = std::max(1e-3f, c.radius * rs);
            const float half = std::max(0.0f, c.height * s.y * 0.5f - r);
            if (half <= 1e-4f) shape = new JPH::SphereShape(r);
            else shape = new JPH::CapsuleShape(half, r);
            break;
        }
        case ColliderComponent::Shape::Cylinder: {
            const float r = std::max(1e-3f, c.radius * rs);
            const float half = std::max(1e-3f, c.height * s.y * 0.5f);
            shape = new JPH::CylinderShape(half, r, std::min({0.05f, half * 0.5f, r * 0.5f}));
            break;
        }
        case ColliderComponent::Shape::Convex:
        case ColliderComponent::Shape::Mesh: {
            if (!entry.mesh) return {};
            MeshKind kind = c.shape == ColliderComponent::Shape::Mesh ? kTriangles : c.decompose ? kDecomposed : kHull;
            if (kind == kTriangles && dynamic) {
                // Jolt triangle meshes have no volume (no mass properties) and do not collide
                // with other meshes: dynamic bodies use the convex decomposition instead.
                if (warned_dynamic_mesh_.insert(entry.mesh.get()).second)
                    GAMUT_LOG_WARN("physics", "a dynamic body uses a mesh collider; simulating its convex decomposition instead");
                kind = kDecomposed;
            }
            JPH::ShapeRefC base = mesh_shape(entry.mesh, kind, kind == kDecomposed ? std::clamp(c.max_hulls, 1u, 256u) : 0u);
            if (!base) return {};
            shape = base;
            if (!nearly_equal(s, math::Vec3{1, 1, 1}, 1e-6f)) {
                // Keep mirroring (negative scale flips mesh winding in Jolt); avoid degenerate axes.
                const auto axis = [](float v) { return std::fabs(v) < 1e-4f ? std::copysign(1e-4f, v) : v; };
                const JPH::Vec3 js = base->MakeScaleValid(to_jolt(math::Vec3{axis(s.x), axis(s.y), axis(s.z)}));
                shape = new JPH::ScaledShape(base, js);
            }
            break;
        }
        }
        const math::Vec3 off{c.offset.x * s.x, c.offset.y * s.y, c.offset.z * s.z};
        if (math::length(off) > 1e-6f) {
            JPH::RotatedTranslatedShapeSettings rts(to_jolt(off), JPH::Quat::sIdentity(), shape);
            auto res = rts.Create();
            if (res.IsValid()) shape = res.Get();
        }
        return shape;
    }

    bool create(Entity e, const ColliderComponent& col, const RigidBodyComponent* rb, const Pose& pose, math::Vec3 scale,
                Entry& out) {
        JPH::EMotionType motion = JPH::EMotionType::Static;
        if (rb && rb->type == BodyType::Dynamic) motion = JPH::EMotionType::Dynamic;
        else if (rb && rb->type == BodyType::Kinematic) motion = JPH::EMotionType::Kinematic;
        JPH::ShapeRefC shape = make_shape(col, scale, out, motion == JPH::EMotionType::Dynamic);
        if (!shape) return false;
        // Triggers without a dynamic body are kinematic so they can detect static/kinematic bodies.
        if (col.is_trigger && motion == JPH::EMotionType::Static) motion = JPH::EMotionType::Kinematic;
        const bool moving = motion != JPH::EMotionType::Static;
        JPH::BodyCreationSettings bcs(shape, to_jolt_r(pose.position), to_jolt(pose.rotation), motion,
                                      make_layer(std::min<std::uint32_t>(col.layer, 15u), col.mask, moving));
        bcs.mUserData = encode(e);
        out.group = next_group_++;
        bcs.mCollisionGroup = JPH::CollisionGroup(group_filter_, out.group, 0);
        bcs.mFriction = std::max(0.0f, col.friction);
        bcs.mRestitution = std::clamp(col.restitution, 0.0f, 1.0f);
        bcs.mIsSensor = col.is_trigger;
        if (col.is_trigger) bcs.mCollideKinematicVsNonDynamic = true;
        if (rb) {
            bcs.mLinearDamping = std::max(0.0f, rb->linear_damping);
            bcs.mAngularDamping = std::max(0.0f, rb->angular_damping);
            bcs.mGravityFactor = rb->gravity_scale;
            bcs.mMotionQuality = rb->continuous ? JPH::EMotionQuality::LinearCast : JPH::EMotionQuality::Discrete;
            if (motion == JPH::EMotionType::Dynamic) {
                bcs.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
                bcs.mMassPropertiesOverride.mMass = std::max(1e-4f, rb->mass);
                bcs.mLinearVelocity = to_jolt(rb->linear_velocity);
                bcs.mAngularVelocity = to_jolt(rb->angular_velocity);
                if (rb->lock_rotation) bcs.mAllowedDOFs = JPH::EAllowedDOFs::TranslationX | JPH::EAllowedDOFs::TranslationY | JPH::EAllowedDOFs::TranslationZ;
            }
            if (rb->type == BodyType::Kinematic) bcs.mCollideKinematicVsNonDynamic = col.is_trigger;
        }
        const bool awake = moving && (!rb || rb->start_awake);
        out.id = system_->GetBodyInterface().CreateAndAddBody(bcs, awake ? JPH::EActivation::Activate
                                                                          : JPH::EActivation::DontActivate);
        if (out.id.IsInvalid()) {
            if (!warned_) GAMUT_LOG_WARN("physics", "body limit reached ({} bodies)", settings_.max_bodies);
            warned_ = true;
            return false;
        }
        out.motion = motion;
        out.collider = col;
        out.has_rb = rb != nullptr;
        if (rb) out.rb = *rb;
        out.scale = scale;
        out.position = pose.position;
        out.rotation = pose.rotation;
        return true;
    }

    void destroy(Entry& b) {
        if (b.id.IsInvalid()) return;
        // Constraints keep raw body pointers: drop the ones on this body before it is freed. sync_joints
        // rebuilds them against the replacement body.
        for (auto& [k, j] : joints_)
            if (j.c && (j.a == b.id || j.b == b.id)) {
                destroy_joint(j);
                j.a = {};
            }
        for (auto& [k, v] : vehicles_)
            if (v.body == b.id) destroy_vehicle(v); // sync_vehicles rebuilds it on the new body
        auto& bi = system_->GetBodyInterface();
        bi.RemoveBody(b.id);
        bi.DestroyBody(b.id);
        b.id = {};
    }

    // ---- height fields (terrain) ----

    struct Field {
        JPH::BodyID id;
        JPH::Ref<JPH::HeightFieldShape> shape;
        std::uint64_t revision{0};
        std::uint64_t height_revision{0};
        math::Vec3 position;
        math::Quat rotation;
        std::uint64_t seen{0};
    };

    void destroy_field(Field& f) {
        if (f.id.IsInvalid()) return;
        auto& bi = system_->GetBodyInterface();
        bi.RemoveBody(f.id);
        bi.DestroyBody(f.id);
        f.id = {};
    }

    static_assert(kHeightfieldHole == JPH::HeightFieldShapeConstants::cNoCollisionValue);

    bool create_field(Entity e, const StaticHeightfieldComponent& c, const Pose& pose, Field& out) {
        const std::uint32_t n = c.resolution;
        if (n < 2 || !c.heights || c.heights->size() != static_cast<std::size_t>(n) * n) return false;
        JPH::HeightFieldShapeSettings hs(c.heights->data(), JPH::Vec3(c.offset.x, c.offset.y, c.offset.z),
                                         JPH::Vec3(std::max(c.spacing.x, 1e-4f), 1.0f, std::max(c.spacing.y, 1e-4f)), n);
        hs.mBlockSize = n >= 1025 ? 4 : 2;
        // Quantize to about a millimetre per sample relative to each block's range.
        hs.mBitsPerSample = std::max<std::uint32_t>(8, hs.CalculateBitsPerSampleForError(0.001f));
        if (c.height_range.y > c.height_range.x) { // reserve the range later in-place edits need
            hs.mMinHeightValue = c.height_range.x;
            hs.mMaxHeightValue = c.height_range.y;
        }
        auto res = hs.Create();
        if (res.HasError()) {
            GAMUT_LOG_WARN("physics", "height field: {}", res.GetError().c_str());
            return false;
        }
        JPH::BodyCreationSettings bcs(res.Get(), to_jolt_r(pose.position), to_jolt(pose.rotation), JPH::EMotionType::Static,
                                      make_layer(std::min<std::uint32_t>(c.layer, 15u), c.mask, false));
        bcs.mUserData = encode(e);
        bcs.mFriction = std::max(0.0f, c.friction);
        bcs.mRestitution = std::clamp(c.restitution, 0.0f, 1.0f);
        out.id = system_->GetBodyInterface().CreateAndAddBody(bcs, JPH::EActivation::DontActivate);
        if (out.id.IsInvalid()) return false;
        out.shape = static_cast<JPH::HeightFieldShape*>(const_cast<JPH::Shape*>(res.Get().GetPtr()));
        out.revision = c.revision;
        out.height_revision = c.height_revision;
        ++field_builds_;
        out.position = pose.position;
        out.rotation = pose.rotation;
        return true;
    }

    // Rewrites the samples in `c.dirty` (rounded out to the shape's blocks) in place. False when
    // the rectangle is invalid or a height lies outside what the shape can encode: the caller
    // then rebuilds the shape.
    bool update_field(const StaticHeightfieldComponent& c, const Pose& pose, Field& f) {
        const std::uint32_t n = c.resolution;
        if (!f.shape || !c.heights || c.heights->size() != static_cast<std::size_t>(n) * n) return false;
        if (c.dirty.empty()) return true;
        if (c.dirty.x1 >= n || c.dirty.z1 >= n) return false;
        const float lo = f.shape->GetMinHeightValue(), hi = f.shape->GetMaxHeightValue();
        const std::uint32_t bs = f.shape->GetBlockSize(), count = f.shape->GetSampleCount();
        const std::uint32_t x0 = c.dirty.x0 / bs * bs, z0 = c.dirty.z0 / bs * bs;
        const std::uint32_t x1 = std::min(count, (c.dirty.x1 / bs + 1) * bs), z1 = std::min(count, (c.dirty.z1 / bs + 1) * bs);
        const std::uint32_t sx = x1 - x0, sz = z1 - z0;
        std::vector<float> block(static_cast<std::size_t>(sx) * sz, JPH::HeightFieldShapeConstants::cNoCollisionValue);
        float ymin = hi, ymax = lo;
        bool any_hole = false;
        for (std::uint32_t z = z0; z < z1; ++z)
            for (std::uint32_t x = x0; x < x1; ++x) {
                if (x >= n || z >= n) continue; // padding beyond the field has no collision
                const float raw = (*c.heights)[static_cast<std::size_t>(z) * n + x];
                if (raw == kHeightfieldHole) { // the block is prefilled with no-collision
                    any_hole = true;
                    continue;
                }
                const float y = c.offset.y + raw;
                if (!(y >= lo && y <= hi)) return false;
                block[static_cast<std::size_t>(z - z0) * sx + (x - x0)] = y;
                ymin = std::min(ymin, y);
                ymax = std::max(ymax, y);
            }
        if (any_hole || ymin > ymax) { // something may stand where the ground went: wake the whole range
            ymin = lo;
            ymax = hi;
        }
        const JPH::Vec3 com = f.shape->GetCenterOfMass();
        f.shape->SetHeights(x0, z0, sx, sz, block.data(), static_cast<std::intptr_t>(sx), *temp_);
        auto& bi = system_->GetBodyInterface();
        bi.NotifyShapeChanged(f.id, com, false, JPH::EActivation::DontActivate);
        // Wake bodies resting on the edited area so they fall into a dug hole or ride up a bump.
        const math::Vec3 a{c.offset.x + static_cast<float>(x0) * c.spacing.x, ymin - 0.5f, c.offset.z + static_cast<float>(z0) * c.spacing.y};
        const math::Vec3 b{c.offset.x + static_cast<float>(x1) * c.spacing.x, ymax + 2.0f, c.offset.z + static_cast<float>(z1) * c.spacing.y};
        const JPH::AABox local(JPH::Vec3(a.x, a.y, a.z), JPH::Vec3(b.x, b.y, b.z));
        const JPH::Mat44 m = JPH::Mat44::sRotationTranslation(to_jolt(pose.rotation), JPH::Vec3(pose.position.x, pose.position.y, pose.position.z));
        bi.ActivateBodiesInAABox(local.Transformed(m), {}, {});
        ++field_updates_;
        return true;
    }

    void sync_heightfields(scene::Scene& scene) {
        auto& bi = system_->GetBodyInterface();
        scene.world().each<StaticHeightfieldComponent>([&](Entity e, StaticHeightfieldComponent& c) {
            const Pose pose = world_pose(scene, e);
            auto it = fields_.find(e.bits());
            if (it != fields_.end() && it->second.revision != c.revision) {
                destroy_field(it->second);
                fields_.erase(it);
                it = fields_.end();
            }
            if (it == fields_.end()) {
                Field f;
                if (!create_field(e, c, pose, f)) return;
                it = fields_.emplace(e.bits(), f).first;
            }
            if (it->second.height_revision != c.height_revision) {
                if (update_field(c, pose, it->second)) {
                    it->second.height_revision = c.height_revision;
                } else {
                    destroy_field(it->second);
                    fields_.erase(it);
                    Field f;
                    if (!create_field(e, c, pose, f)) return;
                    it = fields_.emplace(e.bits(), f).first;
                }
            }
            c.dirty = {};
            Field& f = it->second;
            f.seen = generation_;
            if (!nearly_equal(pose.position, f.position) || !nearly_equal(pose.rotation, f.rotation)) {
                bi.SetPositionAndRotation(f.id, to_jolt_r(pose.position), to_jolt(pose.rotation), JPH::EActivation::DontActivate);
                f.position = pose.position;
                f.rotation = pose.rotation;
            }
        });
        for (auto it = fields_.begin(); it != fields_.end();) {
            if (it->second.seen != generation_) {
                destroy_field(it->second);
                it = fields_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // ---- characters ----

    void sync_characters(scene::Scene& scene) {
        scene.world().each<CharacterControllerComponent>([&](Entity e, CharacterControllerComponent& comp) {
            const Pose pose = world_pose(scene, e);
            auto it = chars_.find(e.bits());
            // A new character starts at the component's velocity; one rebuilt for a component edit
            // keeps its live velocity unless the edit was to `velocity` itself.
            JPH::Vec3 velocity = to_jolt(comp.velocity);
            // Walking input and a pending jump follow the same rule (ADR-1290).
            JPH::Vec3 desired{comp.walk.x, 0, comp.walk.z};
            float jump = std::max(0.0f, comp.jump);
            if (it != chars_.end() && !(it->second.comp == comp)) {
                if (it->second.comp.velocity == comp.velocity) velocity = it->second.ch->GetLinearVelocity();
                if (it->second.comp.walk == comp.walk) desired = it->second.desired;
                if (it->second.comp.jump == comp.jump) jump = it->second.jump;
                destroy_character(it->second);
                chars_.erase(it);
                it = chars_.end();
            }
            if (it == chars_.end()) {
                Character c;
                create_character(e, comp, pose.position, c);
                c.ch->SetLinearVelocity(velocity);
                c.desired = desired;
                c.jump = jump;
                it = chars_.emplace(e.bits(), std::move(c)).first;
            }
            Character& c = it->second;
            c.seen = generation_;
            if (!nearly_equal(pose.position, c.position, 1e-4f)) { // gameplay teleported the character
                c.ch->SetPosition(to_jolt_r(pose.position));
                c.position = pose.position;
            }
        });
        for (auto it = chars_.begin(); it != chars_.end();) {
            if (it->second.seen != generation_) {
                destroy_character(it->second);
                it = chars_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // Capsule with its origin at the feet: the centre sits half + r above them.
    static JPH::ShapeRefC character_shape(float radius, float height) {
        const float r = std::max(0.05f, radius);
        const float half = std::max(0.01f, height * 0.5f - r);
        JPH::RotatedTranslatedShapeSettings rts(JPH::Vec3(0, half + r, 0), JPH::Quat::sIdentity(), new JPH::CapsuleShape(half, r));
        return rts.Create().Get();
    }

    std::optional<bool> touching(const scene::Scene& scene, Entity a, Entity b, float margin) const override {
        const JPH::BodyID ia = body_of(a), ib = body_of(b);
        if (ia.IsInvalid() || ib.IsInvalid()) return std::nullopt;
        const auto& bi = system_->GetBodyInterface();
        const JPH::RefConst<JPH::Shape> sa = bi.GetShape(ia), sb = bi.GetShape(ib);
        if (!sa || !sb) return std::nullopt;
        // Centre-of-mass frames at the entities' current poses, B expressed relative to A.
        const Pose pa = world_pose(scene, a), pb = world_pose(scene, b);
        const JPH::Mat44 ta = JPH::Mat44::sRotationTranslation(to_jolt(pa.rotation), to_jolt(pa.position)) *
                              JPH::Mat44::sTranslation(sa->GetCenterOfMass());
        const JPH::Mat44 tb = JPH::Mat44::sRotationTranslation(to_jolt(pb.rotation), to_jolt(pb.position)) *
                              JPH::Mat44::sTranslation(sb->GetCenterOfMass());
        JPH::CollideShapeSettings cs;
        cs.mMaxSeparationDistance = std::max(0.0f, margin);
        JPH::AnyHitCollisionCollector<JPH::CollideShapeCollector> hit;
        const JPH::SubShapeIDCreator c1, c2;
        JPH::CollisionDispatch::sCollideShapeVsShape(sa, sb, JPH::Vec3::sOne(), JPH::Vec3::sOne(), JPH::Mat44::sIdentity(),
                                                     ta.InversedRotationTranslation() * tb, c1, c2, cs, hit);
        return hit.HadHit();
    }

    bool set_character_height(Entity e, float height) override {
        const auto it = chars_.find(e.bits());
        return it != chars_.end() && set_character_size(e, height, it->second.radius);
    }

    bool set_character_size(Entity e, float height, float radius) override {
        auto it = chars_.find(e.bits());
        if (it == chars_.end() || !std::isfinite(height) || !std::isfinite(radius)) return false;
        Character& c = it->second;
        const float r = std::max(0.05f, radius);
        const float h = std::max(height, 2.0f * r + 0.02f);
        if (std::abs(h - c.height) < 1e-4f && std::abs(r - c.radius) < 1e-4f) return true;
        JPH::ShapeRefC shape = character_shape(r, h);
        const JPH::ObjectLayer layer = make_layer(std::min<std::uint32_t>(c.comp.layer, 15u), c.comp.mask, true);
        const QueryBodyFilter bf(c.ch->GetInnerBodyID(), ragdoll_ids(e));
        // Shrinking always fits; growing (taller or wider) is refused if the bigger capsule would
        // sink more than a couple of centimetres into something.
        const bool shrinking = h <= c.height + 1e-4f && r <= c.radius + 1e-4f;
        const float max_penetration = shrinking ? std::numeric_limits<float>::max() : 0.02f;
        if (!c.ch->SetShape(shape, max_penetration, system_->GetDefaultBroadPhaseLayerFilter(layer), system_->GetDefaultLayerFilter(layer),
                            bf, {}, *temp_))
            return false;
        c.ch->SetInnerBodyShape(shape);
        c.height = h;
        c.radius = r;
        return true;
    }

    void create_character(Entity e, const CharacterControllerComponent& comp, math::Vec3 feet, Character& out) {
        const float r = std::max(0.05f, comp.radius);
        JPH::ShapeRefC shape = character_shape(comp.radius, comp.height);
        out.height = std::max(comp.height, 2.0f * r + 0.02f);
        out.radius = r;
        JPH::Ref<JPH::CharacterVirtualSettings> cs = new JPH::CharacterVirtualSettings();
        cs->mShape = shape;
        cs->mInnerBodyShape = shape; // a kinematic twin so raycasts, triggers and dynamic bodies see it
        cs->mInnerBodyLayer = make_layer(std::min<std::uint32_t>(comp.layer, 15u), comp.mask, true);
        cs->mMaxSlopeAngle = JPH::DegreesToRadians(std::clamp(comp.max_slope, 1.0f, 89.0f));
        cs->mMass = std::max(0.1f, comp.mass);
        cs->mMaxStrength = std::max(0.0f, comp.push_force);
        // Contacts below the lower hemisphere centre support the character.
        cs->mSupportingVolume = JPH::Plane(JPH::Vec3::sAxisY(), -r);
        cs->mEnhancedInternalEdgeRemoval = true;
        out.ch = new JPH::CharacterVirtual(cs, to_jolt_r(feet), JPH::Quat::sIdentity(), encode(e), system_.get());
        out.comp = comp;
        out.position = feet;
        if (!out.ch->GetInnerBodyID().IsInvalid())
            system_->GetBodyInterface().SetUserData(out.ch->GetInnerBodyID(), encode(e));
        const JPH::ObjectLayer layer = cs->mInnerBodyLayer;
        const QueryBodyFilter bf(out.ch->GetInnerBodyID());
        out.ch->RefreshContacts(system_->GetDefaultBroadPhaseLayerFilter(layer), system_->GetDefaultLayerFilter(layer), bf,
                                {}, *temp_);
    }

    void destroy_character(Character& c) {
        c.ch = nullptr; // the destructor removes the inner body
    }

    void update_characters(float dt) {
        if (chars_.empty() || dt <= 0) return;
        GAMUT_PROFILE_SCOPE("physics.characters");
        for (auto& [key, c] : chars_) {
            JPH::CharacterVirtual& ch = *c.ch;
            const CharacterControllerComponent& comp = c.comp;
            const JPH::Vec3 gravity = system_->GetGravity() * comp.gravity_scale;
            ch.UpdateGroundVelocity();
            const JPH::Vec3 up = ch.GetUp();
            const JPH::Vec3 current = ch.GetLinearVelocity();
            const JPH::Vec3 vertical = up * up.Dot(current);
            const JPH::Vec3 horizontal = current - vertical;
            const JPH::Vec3 ground = ch.GetGroundVelocity();
            const bool on_ground = ch.GetGroundState() == JPH::CharacterBase::EGroundState::OnGround;
            // Moving towards the ground (not launched off it this step) = keep the feet planted.
            const bool settled = (vertical - up * up.Dot(ground)).Dot(up) < 0.1f;
            const bool planted = on_ground && settled && c.jump <= 0;
            JPH::Vec3 v;
            if (on_ground && settled) {
                v = ground + c.desired; // ride moving platforms
                if (c.jump > 0) v += up * c.jump;
            } else {
                const float k = comp.air_control >= 1.0f ? 1.0f
                                                         : 1.0f - std::exp(-std::max(0.0f, comp.air_control) * 12.0f * dt);
                v = vertical + horizontal + (c.desired - horizontal) * k;
            }
            c.jump = 0;
            // On walkable ground only the part of gravity pressing into the surface applies, so characters
            // stand still on slopes up to max_slope instead of creeping downhill.
            if (planted) v += ch.GetGroundNormal() * ch.GetGroundNormal().Dot(gravity) * dt;
            else v += gravity * dt;
            ch.SetLinearVelocity(v);
            JPH::CharacterVirtual::ExtendedUpdateSettings us;
            const float step = std::max(0.0f, comp.step_height);
            us.mStickToFloorStepDown = JPH::Vec3(0, -step, 0);
            us.mWalkStairsStepUp = JPH::Vec3(0, step, 0);
            const JPH::ObjectLayer layer = make_layer(std::min<std::uint32_t>(comp.layer, 15u), comp.mask, true);
            const Entity owner{static_cast<std::uint32_t>(key), static_cast<std::uint32_t>(key >> 32)};
            const QueryBodyFilter bf(ch.GetInnerBodyID(), ragdoll_ids(owner)); // never collide with its own ragdoll
            ch.ExtendedUpdate(dt, gravity, us, system_->GetDefaultBroadPhaseLayerFilter(layer),
                              system_->GetDefaultLayerFilter(layer), bf, {}, *temp_);
        }
    }

    // ---- ragdolls (ADR-0091) ----

    struct RagdollBody {
        Entity entity;
        int anchor{-1};              // nearest bone ancestor (skeleton parent), -1 for root bones
        std::vector<Entity> between; // scene ancestors between this bone and `anchor`, nearest first
        RagdollBoneComponent comp;
        math::Vec3 target_pos;       // animated local pose, captured after animation each frame
        math::Quat target_rot;
        math::Vec3 written_pos;      // local pose last written by update_ragdoll_poses
        math::Quat written_rot;
        math::Vec3 sim_pos;          // world pose after the last step
        math::Quat sim_rot;
        math::Vec3 target_world;     // world position of the target pose (pose_error)
        math::Vec3 world_scale{1, 1, 1};
        float mass{1};
        float drive_inertia{0}; // rest-pose inertia of the bone's subtree about its joint (kg m^2)
        math::Vec3 local_dir{0, 1, 0}; // bone axis (pivot to tip) in the bone's frame
        float length{0};
        RagdollBoneDrive drive;        // controller layer (ADR-1310), reset on rebuild
        math::Quat target_rel;         // animated rotation relative to the parent bone, last drive
        JPH::BodyID id;
    };
    struct RagdollEntry {
        RagdollComponent comp;
        std::vector<RagdollBody> bones;
        JPH::Ref<JPH::RagdollSettings> settings;
        JPH::Ref<JPH::Ragdoll> ragdoll;
        JPH::Ref<JPH::GroupFilterTable> table; // bone subgroups 0..n-1, the owner's character capsule n
        JPH::CollisionGroup::GroupID group{0};
        RagdollComponent::Mode applied{RagdollComponent::Mode::Off};
        bool applied_pin{false};
        bool wrote{false};   // the bones currently show the simulation
        bool has_sim{false}; // sim poses are valid
        bool has_target{false};
        // Get-up blend (ADR-0158): local poses of the lying ragdoll, faded into the animation.
        std::vector<std::pair<math::Vec3, math::Quat>> get_up_from;
        float get_up_elapsed{0}, get_up_duration{0};
        JPH::BodyID character; // inner body of a CharacterController on the root
        std::uint64_t seen{0};
        float pose_error{0};
    };

    static constexpr std::size_t kMaxRagdollBones = 256;

    static void gather_bones(const scene::Scene& scene, Entity e, int anchor, std::vector<Entity> path,
                             std::vector<RagdollBody>& out, int depth) {
        if (depth > 128 || out.size() >= kMaxRagdollBones) return;
        if (const auto* bc = scene.world().get<RagdollBoneComponent>(e)) {
            RagdollBody b;
            b.entity = e;
            b.anchor = anchor;
            b.between.assign(path.rbegin(), path.rend());
            b.comp = *bc;
            anchor = static_cast<int>(out.size());
            out.push_back(std::move(b));
            path.clear();
        } else if (anchor >= 0) {
            path.push_back(e);
        }
        for (const Entity c : scene.children(e)) gather_bones(scene, c, anchor, path, out, depth + 1);
    }

    static math::Mat4 local_matrix(const scene::Scene& scene, Entity e) {
        const auto* t = scene.world().get<scene::Transform>(e);
        return t ? math::Mat4::trs(t->position, t->rotation, t->scale) : math::Mat4::identity();
    }

    // World matrix of bone i's scene parent, given world matrices of the bones before it.
    static math::Mat4 parent_world(const scene::Scene& scene, const RagdollEntry& r, std::size_t i,
                                   const std::vector<math::Mat4>& worlds) {
        const RagdollBody& b = r.bones[i];
        if (b.anchor < 0) {
            const Entity p = scene.parent(b.entity);
            return p.is_null() ? math::Mat4::identity() : scene.world_matrix(p);
        }
        math::Mat4 m = worlds[static_cast<std::size_t>(b.anchor)];
        for (auto it = b.between.rbegin(); it != b.between.rend(); ++it) m = m * local_matrix(scene, *it);
        return m;
    }

    // Local pose the bodies are driven to: the animated target, or during a get-up the same blend
    // the bones show, so kinematic bodies sweep up with the visible pose instead of snapping.
    static float get_up_weight(const RagdollEntry& r) {
        const float x = std::clamp(r.get_up_elapsed / std::max(r.get_up_duration, 1e-4f), 0.0f, 1.0f);
        return x * x * (3.0f - 2.0f * x);
    }
    static std::pair<math::Vec3, math::Quat> drive_target(const RagdollEntry& r, std::size_t i) {
        const RagdollBody& b = r.bones[i];
        if (r.get_up_from.size() != r.bones.size()) return {b.target_pos, b.target_rot};
        const float k = get_up_weight(r);
        return {math::lerp(r.get_up_from[i].first, b.target_pos, k), math::normalize(math::slerp(r.get_up_from[i].second, b.target_rot, k))};
    }

    static bool same_build(const RagdollEntry& r, const RagdollComponent& c, const std::vector<RagdollBody>& bones) {
        const RagdollComponent& a = r.comp;
        if (a.total_mass != c.total_mass || a.friction != c.friction || a.linear_damping != c.linear_damping ||
            a.angular_damping != c.angular_damping || a.layer != c.layer || a.mask != c.mask)
            return false; // motors, blend, mode and pinning apply live
        if (r.bones.size() != bones.size()) return false;
        for (std::size_t i = 0; i < bones.size(); ++i)
            if (r.bones[i].entity != bones[i].entity || r.bones[i].anchor != bones[i].anchor ||
                !(r.bones[i].comp == bones[i].comp) || r.bones[i].between != bones[i].between)
                return false;
        return true;
    }

    // Jolt's frequency mode tunes a joint spring against the two bodies it connects, so a shoulder
    // motor "at 8 Hz" really moves the whole arm far slower and underdamped. Converting to stiffness
    // and damping from the inertia of everything the joint carries makes motor_frequency and
    // motor_damping hold for the limb as a whole.
    static bool is_identity(const math::Quat& q) {
        return std::abs(q.x) < 1e-6f && std::abs(q.y) < 1e-6f && std::abs(q.z) < 1e-6f;
    }
    static bool finite(const math::Quat& q) {
        return std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z) && std::isfinite(q.w) &&
               q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w > 1e-12f;
    }
    static float bone_strength(const RagdollBody& b) {
        return std::max(0.0f, b.comp.strength) * std::clamp(b.drive.strength, 0.0f, 4.0f);
    }
    static JPH::MotorSettings motor_for(const RagdollComponent& c, const RagdollBody& b) {
        const float torque = std::max(0.0f, c.max_motor_torque * bone_strength(b));
        const float f = std::max(0.01f, c.motor_frequency), zeta = std::max(0.0f, c.motor_damping);
        // Drive stiffness scales the spring (muscle tone); damping follows sqrt so the damping
        // ratio is kept when a controller softens or stiffens a joint (ADR-1310).
        const float tone = std::clamp(b.drive.stiffness, 0.0f, 4.0f);
        if (b.drive_inertia <= 0) return {f * std::sqrt(tone), zeta, 0.0f, torque};
        const float w = 2.0f * 3.14159265358979f * f;
        return {JPH::ESpringMode::StiffnessAndDamping, b.drive_inertia * w * w * tone,
                2.0f * zeta * b.drive_inertia * w * std::sqrt(tone), 0.0f, torque};
    }

    bool build_ragdoll(const scene::Scene& scene, Entity root, RagdollEntry& r) {
        const std::size_t n = r.bones.size();
        std::vector<Pose> poses(n);
        for (std::size_t i = 0; i < n; ++i) poses[i] = world_pose(scene, r.bones[i].entity);
        JPH::Ref<JPH::Skeleton> skeleton = new JPH::Skeleton();
        r.settings = new JPH::RagdollSettings();
        r.settings->mSkeleton = skeleton;
        r.settings->mParts.resize(n);
        std::vector<float> volume(n, 0.0f);
        constexpr float pi = 3.14159265358979f;
        const JPH::ObjectLayer layer = make_layer(std::min<std::uint32_t>(r.comp.layer, 15u), r.comp.mask, true);
        std::vector<JPH::Mat44> mats(n);
        for (std::size_t i = 0; i < n; ++i) {
            RagdollBody& b = r.bones[i];
            const Pose& pose = poses[i];
            skeleton->AddJoint("bone" + std::to_string(i), b.anchor);
            const float radius_scale = std::isfinite(b.comp.radius_scale) ? std::clamp(b.comp.radius_scale, 0.1f, 10.0f) : 1.0f;
            const float radius = std::max(0.005f, b.comp.radius * radius_scale);
            int child = -1;
            for (std::size_t j = i + 1; j < n && child < 0; ++j)
                if (r.bones[j].anchor == static_cast<int>(i)) child = static_cast<int>(j);
            // A leaf bone with a plain child entity (a toe or head-top end joint) runs towards it,
            // so feet lie along the toes instead of continuing the shin (ADR-1310).
            Pose tip;
            const Entity tip_entity = child < 0 ? ragdoll_tip(scene, b.entity) : Entity{};
            const bool has_tip = !tip_entity.is_null();
            if (has_tip) tip = world_pose(scene, tip_entity);
            math::Vec3 dir;
            float len = 0;
            ragdoll_bone_axis(pose, child >= 0 ? &poses[static_cast<std::size_t>(child)] : has_tip ? &tip : nullptr,
                              b.anchor >= 0 ? &poses[static_cast<std::size_t>(b.anchor)] : nullptr, b.comp, dir, len);
            const math::Vec3 local_dir = math::normalize(pose.rotation.conjugate().rotate(dir));
            b.local_dir = local_dir;
            b.length = len;
            const float back = std::max(0.0f, b.comp.behind);
            const float full = len + back;
            JPH::Ref<JPH::Shape> inner;
            switch (b.comp.shape) {
            case RagdollBoneComponent::Shape::Capsule: {
                const float half = std::max(full * 0.5f - radius, 0.005f);
                inner = new JPH::CapsuleShape(half, radius);
                volume[i] = pi * radius * radius * 2.0f * half + 4.0f / 3.0f * pi * radius * radius * radius;
                break;
            }
            case RagdollBoneComponent::Shape::Box: {
                const float half = full * 0.5f;
                inner = new JPH::BoxShape(JPH::Vec3(radius, half, radius), std::min({0.02f, radius * 0.5f, half * 0.5f}));
                volume[i] = 8.0f * radius * radius * half;
                break;
            }
            case RagdollBoneComponent::Shape::Sphere:
                inner = new JPH::SphereShape(radius);
                volume[i] = 4.0f / 3.0f * pi * radius * radius * radius;
                break;
            }
            JPH::RotatedTranslatedShapeSettings rts(to_jolt(local_dir * ((len - back) * 0.5f)),
                                                    JPH::Quat::sFromTo(JPH::Vec3::sAxisY(), to_jolt(local_dir)), inner);
            const JPH::ShapeSettings::ShapeResult shape = rts.Create();
            if (shape.HasError()) {
                GAMUT_LOG_WARN("physics", "ragdoll {}: bone {} shape failed: {}", root.index, b.entity.index,
                                shape.GetError().c_str());
                r.settings = nullptr;
                return false;
            }
            JPH::RagdollSettings::Part& part = r.settings->mParts[i];
            part.SetShape(shape.Get());
            part.mPosition = to_jolt_r(pose.position);
            part.mRotation = to_jolt(pose.rotation);
            part.mMotionType = JPH::EMotionType::Dynamic;
            part.mAllowDynamicOrKinematic = true;
            part.mObjectLayer = layer;
            part.mFriction = std::max(0.0f, r.comp.friction);
            part.mLinearDamping = std::max(0.0f, r.comp.linear_damping);
            part.mAngularDamping = std::max(0.0f, r.comp.angular_damping);
            part.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
            mats[i] = JPH::Mat44::sRotationTranslation(to_jolt(pose.rotation), to_jolt(pose.position));
            b.world_scale = pose.scale;
            if (b.anchor >= 0)
                b.target_rel = math::normalize(poses[static_cast<std::size_t>(b.anchor)].rotation.conjugate() * pose.rotation);
            if (b.anchor >= 0) {
                JPH::Ref<JPH::SwingTwistConstraintSettings> c = new JPH::SwingTwistConstraintSettings();
                c->mSpace = JPH::EConstraintSpace::WorldSpace;
                c->mPosition1 = c->mPosition2 = to_jolt_r(pose.position);
                const math::Vec3 twist = dir;
                // Jolt's constraint space is (twist, plane x twist, plane): mNormalHalfConeAngle limits the
                // rotation about the plane axis and mPlaneHalfConeAngle the rotation about plane x twist.
                // `normal` is the bone's local Z made perpendicular to the bone (local X when the bone
                // itself runs along Z) and the plane axis is normal x twist, so `swing` limits rotation
                // about the plane axis (about local X for a bone along local Y) and `swing_plane` about
                // `normal` (local Z).
                math::Vec3 normal = pose.rotation.rotate({0, 0, 1});
                normal = normal - twist * math::dot(normal, twist);
                if (math::length(normal) < 1e-3f) {
                    normal = pose.rotation.rotate({1, 0, 0});
                    normal = normal - twist * math::dot(normal, twist);
                }
                const JPH::Vec3 normal_j = math::length(normal) < 1e-3f ? to_jolt(twist).GetNormalizedPerpendicular()
                                                                         : to_jolt(math::normalize(normal));
                const JPH::Vec3 plane_j = normal_j.Cross(to_jolt(twist)).Normalized();
                c->mTwistAxis2 = to_jolt(twist);
                c->mPlaneAxis2 = plane_j;
                // Offsets (ADR-1322) turn the parent's frame, so each swing range is centred on a rotation
                // of the bone from its rest pose: swing_offset about the plane axis, swing_plane_offset
                // about the normal. A knee keeps -5..139 degrees instead of +-72.
                const JPH::Quat centre =
                    JPH::Quat::sRotation(plane_j, JPH::DegreesToRadians(std::clamp(b.comp.swing_offset, -180.0f, 180.0f))) *
                    JPH::Quat::sRotation(normal_j, JPH::DegreesToRadians(std::clamp(b.comp.swing_plane_offset, -180.0f, 180.0f)));
                c->mTwistAxis1 = (centre * to_jolt(twist)).Normalized();
                c->mPlaneAxis1 = (centre * plane_j).Normalized();
                c->mNormalHalfConeAngle = JPH::DegreesToRadians(std::clamp(b.comp.swing, 0.0f, 180.0f));
                c->mPlaneHalfConeAngle = JPH::DegreesToRadians(std::clamp(b.comp.swing_plane, 0.0f, 180.0f));
                float lo = std::clamp(b.comp.twist_min, -180.0f, 180.0f), hi = std::clamp(b.comp.twist_max, -180.0f, 180.0f);
                if (lo > hi) std::swap(lo, hi);
                c->mTwistMinAngle = JPH::DegreesToRadians(lo);
                c->mTwistMaxAngle = JPH::DegreesToRadians(hi);
                c->mSwingMotorSettings = c->mTwistMotorSettings = motor_for(r.comp, b);
                part.mToParent = c;
            }
        }
        float shared_volume = 0;
        for (std::size_t i = 0; i < n; ++i)
            if (r.bones[i].comp.mass <= 0) shared_volume += volume[i];
        for (std::size_t i = 0; i < n; ++i) {
            RagdollBody& b = r.bones[i];
            b.mass = b.comp.mass > 0 ? b.comp.mass
                                     : std::max(0.05f, std::max(0.1f, r.comp.total_mass) * volume[i] / std::max(shared_volume, 1e-9f));
            r.settings->mParts[i].mMassPropertiesOverride.mMass = b.mass;
        }
        r.settings->Stabilize();
        // Parent/child pairs and bones overlapping in the authored pose never collide; the owner's
        // character capsule (subgroup n) collides with none of them.
        r.settings->DisableParentChildCollisions(mats.data(), 0.0f);
        const auto* src = static_cast<const JPH::GroupFilterTable*>(r.settings->mParts[0].mCollisionGroup.GetGroupFilter());
        r.table = new JPH::GroupFilterTable(static_cast<JPH::uint>(n + 1));
        for (std::size_t a = 0; a < n; ++a) {
            r.table->DisableCollision(static_cast<JPH::CollisionGroup::SubGroupID>(a), static_cast<JPH::CollisionGroup::SubGroupID>(n));
            for (std::size_t b = a + 1; b < n; ++b)
                if (src && !src->IsCollisionEnabled(static_cast<JPH::CollisionGroup::SubGroupID>(a),
                                                    static_cast<JPH::CollisionGroup::SubGroupID>(b)))
                    r.table->DisableCollision(static_cast<JPH::CollisionGroup::SubGroupID>(a),
                                              static_cast<JPH::CollisionGroup::SubGroupID>(b));
        }
        for (std::size_t i = 0; i < n; ++i)
            r.settings->mParts[i].mCollisionGroup = JPH::CollisionGroup(r.table, 0, static_cast<JPH::CollisionGroup::SubGroupID>(i));
        r.settings->CalculateBodyIndexToConstraintIndex();
        r.settings->CalculateConstraintIndexToBodyIdxPair();
        r.group = next_group_++;
        r.ragdoll = r.settings->CreateRagdoll(r.group, encode(root), system_.get());
        if (!r.ragdoll) {
            GAMUT_LOG_WARN("physics", "ragdoll {}: out of bodies (raise PhysicsSettings::max_bodies)", root.index);
            r.settings = nullptr;
            return false;
        }
        auto& bi = system_->GetBodyInterface();
        std::vector<float> own_inertia(n, 0.0f);
        std::vector<math::Vec3> com(n);
        for (std::size_t i = 0; i < n; ++i) {
            RagdollBody& b = r.bones[i];
            b.id = r.ragdoll->GetBodyID(static_cast<int>(i));
            bi.SetUserData(b.id, encode(b.entity));
            { // Stabilize() may have redistributed mass: keep what Jolt simulates.
                JPH::BodyLockRead lock(system_->GetBodyLockInterface(), b.id);
                if (lock.Succeeded() && lock.GetBody().GetMotionPropertiesUnchecked())
                    if (const float inv = lock.GetBody().GetMotionPropertiesUnchecked()->GetInverseMassUnchecked(); inv > 0)
                        b.mass = 1.0f / inv;
            }
            {
                JPH::BodyLockRead lock(system_->GetBodyLockInterface(), b.id);
                if (lock.Succeeded()) {
                    JPH::MassProperties mp = lock.GetBody().GetShape()->GetMassProperties();
                    mp.ScaleToMass(b.mass);
                    own_inertia[i] = (mp.mInertia(0, 0) + mp.mInertia(1, 1) + mp.mInertia(2, 2)) / 3.0f;
                    com[i] = from_jolt(JPH::Vec3(lock.GetBody().GetCenterOfMassPosition()));
                }
            }
            if (const auto* t = scene.world().get<scene::Transform>(b.entity)) {
                b.target_pos = b.written_pos = t->position;
                b.target_rot = b.written_rot = t->rotation;
            }
            b.sim_pos = b.target_world = poses[i].position;
            b.sim_rot = poses[i].rotation;
            ragdoll_bones_[b.entity.bits()] = {root.bits(), i};
        }
        // Each joint carries its bone and every bone below it (parallel-axis about the joint pivot).
        for (std::size_t j = 0; j < n; ++j)
            for (int i = static_cast<int>(j); i >= 0 && r.bones[static_cast<std::size_t>(i)].anchor >= 0;
                 i = r.bones[static_cast<std::size_t>(i)].anchor) {
                RagdollBody& joint = r.bones[static_cast<std::size_t>(i)];
                const math::Vec3 d = com[j] - poses[static_cast<std::size_t>(i)].position;
                joint.drive_inertia += own_inertia[j] + r.bones[j].mass * math::dot(d, d);
            }
        for (std::size_t i = 0; i < n; ++i)
            if (auto* st = swing_twist(r, i)) st->GetSwingMotorSettings() = st->GetTwistMotorSettings() = motor_for(r.comp, r.bones[i]);
        r.has_sim = true;
        r.has_target = true;
        r.ragdoll->AddToPhysicsSystem(JPH::EActivation::Activate);
        return true;
    }

    void destroy_ragdoll(RagdollEntry& r) {
        if (!r.character.IsInvalid()) system_->GetBodyInterface().SetCollisionGroup(r.character, JPH::CollisionGroup());
        for (const RagdollBody& b : r.bones) ragdoll_bones_.erase(b.entity.bits());
        if (r.ragdoll) r.ragdoll->RemoveFromPhysicsSystem();
        r.ragdoll = nullptr; // destroys the bodies and constraints
        r.settings = nullptr;
    }

    void sync_ragdolls(scene::Scene& scene, float dt) {
        scene.world().each<RagdollComponent>([&](Entity e, RagdollComponent& comp) {
            if (comp.mode == RagdollComponent::Mode::Off) return; // destroyed below as unseen
            std::vector<RagdollBody> bones;
            gather_bones(scene, e, -1, {}, bones, 0);
            if (bones.empty()) {
                if (warned_ragdoll_.insert(e.bits()).second)
                    GAMUT_LOG_WARN("physics", "entity {}: Ragdoll has no RagdollBone descendants; nothing simulated", e.index);
                return;
            }
            auto it = ragdolls_.find(e.bits());
            if (it != ragdolls_.end() && !same_build(it->second, comp, bones)) {
                destroy_ragdoll(it->second);
                ragdolls_.erase(it);
                it = ragdolls_.end();
            }
            if (it == ragdolls_.end()) {
                RagdollEntry r;
                r.comp = comp;
                r.bones = std::move(bones);
                if (!build_ragdoll(scene, e, r)) return;
                // A ragdoll switched on under a moving character keeps its momentum.
                if (const auto c = chars_.find(e.bits()); c != chars_.end() && comp.mode != RagdollComponent::Mode::Kinematic)
                    r.ragdoll->SetLinearVelocity(c->second.ch->GetLinearVelocity());
                it = ragdolls_.emplace(e.bits(), std::move(r)).first;
            }
            RagdollEntry& r = it->second;
            r.comp = comp;
            r.seen = generation_;
            if (const auto c = chars_.find(e.bits()); c != chars_.end()) {
                r.character = c->second.ch->GetInnerBodyID();
                if (!r.character.IsInvalid())
                    system_->GetBodyInterface().SetCollisionGroup(
                        r.character, JPH::CollisionGroup(r.table, r.group, static_cast<JPH::CollisionGroup::SubGroupID>(r.bones.size())));
            } else {
                r.character = JPH::BodyID();
            }
            if (!r.get_up_from.empty()) {
                if (r.comp.mode != RagdollComponent::Mode::Kinematic) r.get_up_from.clear(); // knocked down again
                else r.get_up_elapsed += dt;
            }
            drive_ragdoll(scene, r, dt);
        });
        for (auto it = ragdolls_.begin(); it != ragdolls_.end();) {
            if (it->second.seen != generation_) {
                destroy_ragdoll(it->second);
                it = ragdolls_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void drive_ragdoll(const scene::Scene& scene, RagdollEntry& r, float dt) {
        using Mode = RagdollComponent::Mode;
        auto& bi = system_->GetBodyInterface();
        const Mode mode = r.comp.mode;
        const std::size_t n = r.bones.size();
        const bool pin = mode == Mode::Powered && r.comp.pin_root;
        if (mode != r.applied || pin != r.applied_pin) {
            for (const RagdollBody& b : r.bones) {
                const bool kinematic = mode == Mode::Kinematic || (pin && b.anchor < 0);
                bi.SetMotionType(b.id, kinematic ? JPH::EMotionType::Kinematic : JPH::EMotionType::Dynamic,
                                 JPH::EActivation::Activate);
            }
            if (mode != Mode::Powered)
                for (std::size_t i = 0; i < n; ++i)
                    if (auto* st = swing_twist(r, i)) {
                        st->SetSwingMotorState(JPH::EMotorState::Off);
                        st->SetTwistMotorState(JPH::EMotorState::Off);
                    }
            r.applied = mode;
            r.applied_pin = pin;
        }
        if (mode == Mode::Passive || !r.has_target) return;
        // Target pose: the animated local transforms captured after the last animation update.
        std::vector<math::Mat4> worlds(n);
        std::vector<JPH::Mat44> mats(n);
        for (std::size_t i = 0; i < n; ++i) {
            RagdollBody& b = r.bones[i];
            const auto* t = scene.world().get<scene::Transform>(b.entity);
            const math::Vec3 scale = t ? t->scale : math::Vec3{1, 1, 1};
            const auto [tp, tq] = drive_target(r, i);
            worlds[i] = parent_world(scene, r, i, worlds) * math::Mat4::trs(tp, tq, scale);
            math::Vec3 p, s;
            math::Quat q;
            math::decompose(worlds[i], p, q, s);
            if (b.anchor >= 0) {
                math::Vec3 pp, ps;
                math::Quat pq;
                math::decompose(worlds[static_cast<std::size_t>(b.anchor)], pp, pq, ps);
                pq = math::normalize(pq);
                q = math::normalize(q);
                b.target_rel = math::normalize(pq.conjugate() * q);
                if (!is_identity(b.drive.offset)) {
                    // Controller offset (ADR-1310), in the parent bone's target frame, applied
                    // about this bone's pivot; children inherit it through worlds[].
                    q = math::normalize(pq * math::normalize(b.drive.offset) * pq.conjugate() * q);
                    worlds[i] = math::Mat4::trs(p, q, s);
                }
            }
            b.target_world = p;
            mats[i] = JPH::Mat44::sRotationTranslation(to_jolt(math::normalize(q)), to_jolt(p));
        }
        const float step = std::max(dt, 1e-4f);
        if (mode == Mode::Kinematic) {
            r.ragdoll->DriveToPoseUsingKinematics(JPH::RVec3::sZero(), mats.data(), step);
            return;
        }
        JPH::SkeletonPose pose;
        pose.SetSkeleton(r.settings->mSkeleton);
        pose.SetRootOffset(JPH::RVec3::sZero());
        for (std::size_t i = 0; i < n; ++i) pose.GetJointMatrices()[i] = mats[i];
        pose.CalculateJointStates();
        for (std::size_t i = 0; i < n; ++i)
            if (auto* st = swing_twist(r, i)) st->GetSwingMotorSettings() = st->GetTwistMotorSettings() = motor_for(r.comp, r.bones[i]);
        r.ragdoll->DriveToPoseUsingMotors(pose);
        compensate_gravity(r);
        for (std::size_t i = 0; i < n; ++i) {
            const RagdollBody& b = r.bones[i];
            if (bone_strength(b) <= 0)
                if (auto* st = swing_twist(r, i)) {
                    st->SetSwingMotorState(JPH::EMotorState::Off);
                    st->SetTwistMotorState(JPH::EMotorState::Off);
                }
            if (pin && b.anchor < 0) bi.MoveKinematic(b.id, JPH::RVec3(mats[i].GetTranslation()), mats[i].GetQuaternion(), step);
        }
        r.ragdoll->Activate();
    }

    // Joint torques cancelling the weight each joint carries (its bone and everything below it):
    // tau = (subtree COM - pivot) x (subtree mass * g), applied as -tau to the child and +tau to the
    // parent. Internal, so momentum is unchanged; motors then only correct the remaining error.
    void compensate_gravity(RagdollEntry& r) {
        const float k = std::clamp(r.comp.gravity_compensation, 0.0f, 1.0f);
        if (k <= 0) return;
        auto& bi = system_->GetBodyInterface();
        const std::size_t n = r.bones.size();
        std::vector<float> mass(n);
        std::vector<math::Vec3> moment(n); // sum of mass * COM over the subtree
        for (std::size_t i = 0; i < n; ++i) {
            mass[i] = r.bones[i].mass;
            moment[i] = from_jolt(JPH::Vec3(bi.GetCenterOfMassPosition(r.bones[i].id))) * mass[i];
        }
        for (std::size_t i = n; i-- > 0;)
            if (const int a = r.bones[i].anchor; a >= 0) {
                mass[static_cast<std::size_t>(a)] += mass[i];
                moment[static_cast<std::size_t>(a)] = moment[static_cast<std::size_t>(a)] + moment[i];
            }
        const math::Vec3 g = from_jolt(system_->GetGravity());
        for (std::size_t i = 0; i < n; ++i) {
            const RagdollBody& b = r.bones[i];
            if (b.anchor < 0 || bone_strength(b) <= 0) continue;
            const math::Vec3 com = moment[i] * (1.0f / mass[i]);
            math::Vec3 tau = math::cross(com - b.sim_pos, g * mass[i]) * (-k * std::clamp(b.drive.gravity, 0.0f, 1.0f));
            const float limit = std::max(0.0f, r.comp.max_motor_torque * bone_strength(b));
            if (const float len = math::length(tau); len > limit) tau = tau * (limit / len);
            bi.AddTorque(b.id, to_jolt(tau));
            bi.AddTorque(r.bones[static_cast<std::size_t>(b.anchor)].id, to_jolt(tau * -1.0f));
        }
    }

    JPH::SwingTwistConstraint* swing_twist(RagdollEntry& r, std::size_t bone) {
        const int ci = r.settings->GetConstraintIndexForBodyIndex(static_cast<int>(bone));
        if (ci < 0) return nullptr;
        JPH::TwoBodyConstraint* c = r.ragdoll->GetConstraint(ci);
        return c && c->GetSubType() == JPH::EConstraintSubType::SwingTwist ? static_cast<JPH::SwingTwistConstraint*>(c) : nullptr;
    }

    void read_ragdolls() {
        const auto& bi = system_->GetBodyInterface();
        for (auto& [key, r] : ragdolls_) {
            float err = 0;
            for (RagdollBody& b : r.bones) {
                JPH::RVec3 p;
                JPH::Quat q;
                bi.GetPositionAndRotation(b.id, p, q);
                b.sim_pos = {static_cast<float>(p.GetX()), static_cast<float>(p.GetY()), static_cast<float>(p.GetZ())};
                b.sim_rot = math::normalize(from_jolt(q));
                err += math::length(b.sim_pos - b.target_world);
            }
            r.has_sim = true;
            r.pose_error = r.comp.mode == RagdollComponent::Mode::Passive ? 0.0f : err / static_cast<float>(r.bones.size());
        }
    }

    // ---- vehicles (ADR-0166) ----

    struct Vehicle {
        JPH::Ref<JPH::VehicleConstraint> c;
        JPH::Ref<JPH::VehicleCollisionTester> tester;
        VehicleComponent comp;
        std::vector<VehicleWheelComponent> wheel_comps;
        std::vector<std::uint64_t> wheels;   // entity bits, in Jolt wheel order
        std::vector<math::Vec3> rest;        // authored wheel centres (full droop), chassis space
        JPH::BodyID body;
        std::string error;
        std::uint64_t seen{0};
    };

    static Entity entity_of(std::uint64_t k) {
        return Entity{static_cast<std::uint32_t>(k), static_cast<std::uint32_t>(k >> 32)};
    }

    void sync_vehicles(scene::Scene& scene) {
        auto& ecs = scene.world();
        ecs.each<VehicleComponent>([&](Entity e, VehicleComponent& comp) {
            Vehicle& v = vehicles_[e.bits()];
            v.seen = generation_;
            const auto ib = bodies_.find(e.bits());
            std::string error;
            if (ib == bodies_.end()) error = "needs a Collider and a RigidBody on the same entity";
            else if (ib->second.motion != JPH::EMotionType::Dynamic) error = "the RigidBody must be dynamic";
            std::vector<std::uint64_t> wheels;
            std::vector<VehicleWheelComponent> comps;
            for (const Entity c : scene.children(e))
                if (const auto* w = ecs.get<VehicleWheelComponent>(c)) {
                    wheels.push_back(c.bits());
                    comps.push_back(*w);
                    if (ecs.get<ColliderComponent>(c) && warned_vehicle_.insert(c.bits()).second)
                        GAMUT_LOG_WARN("physics", "entity {}: a VehicleWheel should not have a Collider (the wheel is a "
                                                   "ray/cylinder cast; the collider becomes a separate body)", c.index);
                }
            if (error.empty() && wheels.empty()) error = "has no child entities with VehicleWheel";
            if (!error.empty()) {
                destroy_vehicle(v);
                if (v.error != error) GAMUT_LOG_WARN("physics", "entity {}: vehicle {}; not simulated", e.index, error);
                v.error = error;
                return;
            }
            v.error.clear();
            const JPH::BodyID id = ib->second.id;
            if (v.c && v.body == id && v.comp == comp && v.wheels == wheels && v.wheel_comps == comps) return;
            // Start state (ADR-1293): a new vehicle takes the component's; a rebuild for another
            // edit keeps the live gear, engine speed, wheel spin and input unless those fields changed.
            const bool had = v.c != nullptr;
            const bool keep_drive = had && v.comp.gear == comp.gear && v.comp.engine_rpm == comp.engine_rpm;
            const bool input_edited = had && (v.comp.input_forward != comp.input_forward ||
                                              v.comp.input_steer != comp.input_steer ||
                                              v.comp.input_brake != comp.input_brake ||
                                              v.comp.input_handbrake != comp.input_handbrake);
            int live_gear = 0;
            float live_rpm = 0, live_clutch = 0;
            std::unordered_map<std::uint64_t, std::pair<float, float>> live_spin; // wheel: rad/s, start spin_rpm
            if (had) {
                const auto* ctl = static_cast<const JPH::WheeledVehicleController*>(v.c->GetController());
                live_gear = ctl->GetTransmission().GetCurrentGear();
                live_clutch = ctl->GetTransmission().GetClutchFriction();
                live_rpm = ctl->GetEngine().GetCurrentRPM();
                for (std::size_t i = 0; i < v.wheels.size() && i < v.wheel_comps.size(); ++i)
                    live_spin[v.wheels[i]] = {v.c->GetWheel(static_cast<JPH::uint>(i))->GetAngularVelocity(),
                                              v.wheel_comps[i].spin_rpm};
            }
            // The wheels' Transforms are written by the simulation: keep the authored rest positions
            // across rebuilds of the same wheel set and read them from the scene only for new wheels.
            std::vector<math::Vec3> rest(wheels.size());
            const Pose chassis = world_pose(scene, e);
            const math::Quat inv = chassis.rotation.conjugate();
            for (std::size_t i = 0; i < wheels.size(); ++i) {
                const auto old = std::find(v.wheels.begin(), v.wheels.end(), wheels[i]);
                if (old != v.wheels.end() && v.rest.size() == v.wheels.size())
                    rest[i] = v.rest[static_cast<std::size_t>(old - v.wheels.begin())];
                else
                    rest[i] = inv.rotate(world_pose(scene, entity_of(wheels[i])).position - chassis.position);
            }
            destroy_vehicle(v);
            v.comp = comp;
            v.wheels = std::move(wheels);
            v.wheel_comps = std::move(comps);
            v.rest = std::move(rest);
            v.body = id;
            create_vehicle(v);
            if (!v.c) return;
            auto* ctl = static_cast<JPH::WheeledVehicleController*>(v.c->GetController());
            if (keep_drive) {
                ctl->GetTransmission().Set(live_gear, live_clutch);
                ctl->GetEngine().SetCurrentRPM(live_rpm);
            } else {
                const int gears = static_cast<int>(ctl->GetTransmission().mGearRatios.size());
                ctl->GetTransmission().Set(std::clamp(comp.gear, -1, gears), comp.gear != 0 ? 1.0f : 0.0f);
                if (comp.engine_rpm > 0) ctl->GetEngine().SetCurrentRPM(comp.engine_rpm);
            }
            for (std::size_t i = 0; i < v.wheels.size(); ++i) {
                const auto old = live_spin.find(v.wheels[i]);
                const bool keep = old != live_spin.end() && old->second.second == v.wheel_comps[i].spin_rpm;
                const float spin = keep ? old->second.first : v.wheel_comps[i].spin_rpm * 2.0f * JPH::JPH_PI / 60.0f;
                v.c->GetWheel(static_cast<JPH::uint>(i))->SetAngularVelocity(spin);
            }
            const bool start_input = comp.input_forward != 0 || comp.input_steer != 0 || comp.input_brake != 0 ||
                                     comp.input_handbrake != 0;
            if (had ? input_edited : start_input) {
                VehicleInput in;
                in.forward = comp.input_forward;
                in.steer = comp.input_steer;
                in.brake = comp.input_brake;
                in.handbrake = comp.input_handbrake;
                set_vehicle_input(e, in);
            }
        });
        for (auto it = vehicles_.begin(); it != vehicles_.end();) {
            if (it->second.seen != generation_) {
                destroy_vehicle(it->second);
                vehicle_inputs_.erase(it->first);
                it = vehicles_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void create_vehicle(Vehicle& v) {
        const VehicleComponent& vc = v.comp;
        JPH::VehicleConstraintSettings vs;
        vs.mUp = JPH::Vec3::sAxisY();
        vs.mForward = JPH::Vec3::sAxisZ();
        vs.mMaxPitchRollAngle = JPH::DegreesToRadians(std::clamp(vc.max_pitch_roll, 0.0f, 180.0f));
        for (std::size_t i = 0; i < v.wheels.size(); ++i) {
            const VehicleWheelComponent& w = v.wheel_comps[i];
            auto* ws = new JPH::WheelSettingsWV();
            const float len = std::max(w.suspension_length, 0.0f);
            ws->mPosition = to_jolt(v.rest[i] + math::Vec3{0, len, 0}); // attachment point above the wheel
            ws->mSuspensionDirection = JPH::Vec3(0, -1, 0);
            ws->mSuspensionMaxLength = len;
            ws->mSuspensionMinLength = std::clamp(len - std::max(w.suspension_travel, 0.0f), 0.0f, len);
            ws->mSuspensionSpring.mFrequency = std::max(w.spring_frequency, 0.01f);
            ws->mSuspensionSpring.mDamping = std::clamp(w.spring_damping, 0.0f, 1.0f);
            ws->mRadius = std::max(w.radius, 0.01f);
            ws->mWidth = std::max(w.width, 0.01f);
            ws->mMaxSteerAngle = JPH::DegreesToRadians(std::clamp(w.steer_degrees, 0.0f, 89.0f));
            ws->mMaxBrakeTorque = std::max(w.brake_torque, 0.0f);
            ws->mMaxHandBrakeTorque = std::max(w.handbrake_torque, 0.0f);
            const float grip = std::max(w.grip, 0.0f);
            for (auto& pt : ws->mLongitudinalFriction.mPoints) pt.mY *= grip;
            for (auto& pt : ws->mLateralFriction.mPoints) pt.mY *= grip;
            vs.mWheels.push_back(ws);
        }
        // Axles: wheels whose rest positions share a Z (within 10 cm), left (+X) before right.
        std::vector<std::vector<int>> axles;
        std::vector<std::size_t> order(v.wheels.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return v.rest[a].z > v.rest[b].z; });
        for (const std::size_t i : order) {
            if (axles.empty() || std::abs(v.rest[static_cast<std::size_t>(axles.back().front())].z - v.rest[i].z) > 0.1f)
                axles.emplace_back();
            axles.back().push_back(static_cast<int>(i));
        }
        auto* cs = new JPH::WheeledVehicleControllerSettings();
        cs->mEngine.mMaxTorque = std::max(vc.engine_torque, 0.0f);
        cs->mEngine.mMinRPM = std::max(vc.min_rpm, 1.0f);
        cs->mEngine.mMaxRPM = std::max(vc.max_rpm, cs->mEngine.mMinRPM + 1.0f);
        cs->mTransmission.mShiftUpRPM = std::clamp(vc.shift_up_rpm, cs->mEngine.mMinRPM, cs->mEngine.mMaxRPM);
        cs->mTransmission.mShiftDownRPM = std::clamp(vc.shift_down_rpm, cs->mEngine.mMinRPM, cs->mTransmission.mShiftUpRPM);
        for (auto& axle : axles) {
            std::stable_sort(axle.begin(), axle.end(),
                             [&](int a, int b) { return v.rest[static_cast<std::size_t>(a)].x > v.rest[static_cast<std::size_t>(b)].x; });
            if (axle.size() >= 2 && vc.anti_roll > 0) {
                JPH::VehicleAntiRollBar bar;
                bar.mLeftWheel = axle.front();
                bar.mRightWheel = axle.back();
                bar.mStiffness = vc.anti_roll;
                vs.mAntiRollBars.push_back(bar);
            }
            std::vector<int> driven;
            for (const int i : axle)
                if (v.wheel_comps[static_cast<std::size_t>(i)].driven) driven.push_back(i);
            for (std::size_t k = 0; k < driven.size(); k += 2) {
                JPH::VehicleDifferentialSettings d;
                d.mLeftWheel = driven[k];
                d.mRightWheel = k + 1 < driven.size() ? driven[k + 1] : -1;
                d.mDifferentialRatio = std::max(vc.differential_ratio, 0.01f);
                d.mLimitedSlipRatio = std::max(vc.limited_slip_ratio, 1.0f);
                cs->mDifferentials.push_back(d);
            }
        }
        for (auto& d : cs->mDifferentials) d.mEngineTorqueRatio = 1.0f / static_cast<float>(cs->mDifferentials.size());
        vs.mController = cs;
        {
            JPH::BodyLockWrite lock(system_->GetBodyLockInterface(), v.body);
            if (!lock.Succeeded()) return;
            v.c = new JPH::VehicleConstraint(lock.GetBody(), vs);
        }
        const JPH::ObjectLayer layer = system_->GetBodyInterface().GetObjectLayer(v.body);
        v.tester = new JPH::VehicleCollisionTesterCastCylinder(layer);
        v.c->SetVehicleCollisionTester(v.tester);
        system_->AddConstraint(v.c);
        system_->AddStepListener(v.c);
    }

    void destroy_vehicle(Vehicle& v) {
        if (!v.c) return;
        system_->RemoveStepListener(v.c);
        system_->RemoveConstraint(v.c);
        v.c = nullptr;
        v.tester = nullptr;
        v.body = {};
    }

    void apply_vehicle_inputs() {
        auto& bi = system_->GetBodyInterface();
        for (auto& [k, v] : vehicles_) {
            if (!v.c) continue;
            VehicleInput in;
            if (const auto it = vehicle_inputs_.find(k); it != vehicle_inputs_.end()) in = it->second;
            auto* ctl = static_cast<JPH::WheeledVehicleController*>(v.c->GetController());
            ctl->SetDriverInput(in.forward, in.steer, in.brake, in.handbrake);
            if ((in.forward != 0 || in.steer != 0) && !bi.IsActive(v.body)) bi.ActivateBody(v.body);
        }
    }

    void write_vehicle_wheels(scene::Scene& scene) {
        for (auto& [k, v] : vehicles_) {
            if (!v.c || !scene.world().alive(entity_of(k))) continue;
            const auto ib = bodies_.find(k);
            if (ib == bodies_.end()) continue;
            const math::Vec3 cp = ib->second.position;
            const math::Quat cq = ib->second.rotation;
            for (std::size_t i = 0; i < v.wheels.size(); ++i) {
                const Entity w = entity_of(v.wheels[i]);
                if (!scene.world().alive(w)) continue;
                const JPH::Mat44 m = v.c->GetWheelLocalTransform(static_cast<JPH::uint>(i), JPH::Vec3(-1, 0, 0), JPH::Vec3::sAxisY());
                write_world_pose(scene, w, cp + cq.rotate(from_jolt(m.GetTranslation())),
                                 math::normalize(cq * from_jolt(m.GetQuaternion())));
            }
        }
    }

    void set_vehicle_input(Entity e, const VehicleInput& in) override {
        VehicleInput c;
        c.forward = std::clamp(in.forward, -1.0f, 1.0f);
        c.steer = std::clamp(in.steer, -1.0f, 1.0f);
        c.brake = std::clamp(in.brake, 0.0f, 1.0f);
        c.handbrake = std::clamp(in.handbrake, 0.0f, 1.0f);
        vehicle_inputs_[e.bits()] = c;
    }

    VehicleInput vehicle_input(Entity e) const override {
        const auto it = vehicle_inputs_.find(e.bits());
        return it == vehicle_inputs_.end() ? VehicleInput{} : it->second;
    }

    VehicleState vehicle_state(Entity e) const override {
        VehicleState st;
        const auto it = vehicles_.find(e.bits());
        if (it == vehicles_.end()) {
            st.error = "no VehicleComponent";
            return st;
        }
        const Vehicle& v = it->second;
        st.error = v.error;
        if (!v.c) return st;
        st.valid = true;
        const auto& bi = system_->GetBodyInterface();
        const JPH::Vec3 fwd = bi.GetRotation(v.body) * JPH::Vec3::sAxisZ();
        st.speed = bi.GetLinearVelocity(v.body).Dot(fwd);
        const auto* ctl = static_cast<const JPH::WheeledVehicleController*>(v.c->GetController());
        st.engine_rpm = ctl->GetEngine().GetCurrentRPM();
        st.gear = ctl->GetTransmission().GetCurrentGear();
        for (std::size_t i = 0; i < v.wheels.size(); ++i) {
            const JPH::Wheel* w = v.c->GetWheel(static_cast<JPH::uint>(i));
            VehicleWheelState ws;
            ws.wheel = entity_of(v.wheels[i]);
            ws.contact = w->HasContact();
            ws.suspension = w->GetSuspensionLength();
            ws.steer_degrees = JPH::RadiansToDegrees(w->GetSteerAngle());
            ws.rpm = w->GetAngularVelocity() * 60.0f / (2.0f * JPH::JPH_PI);
            if (ws.contact) ++st.wheels_in_contact;
            st.wheels.push_back(ws);
        }
        return st;
    }

    // ---- joints ----

    void sync_joints(scene::Scene& scene) {
        scene.world().each<JointComponent>([&](Entity e, JointComponent& comp) {
            const auto ia = bodies_.find(e.bits());
            const Entry* other = nullptr;
            bool resolved = ia != bodies_.end();
            if (resolved && !comp.connected.is_nil()) {
                const Entity oe = scene.find(comp.connected);
                const auto ib = oe.is_null() ? bodies_.end() : bodies_.find(oe.bits());
                if (ib == bodies_.end() || oe == e) resolved = false;
                else other = &ib->second;
            }
            // A constraint needs at least one simulated body.
            if (resolved && ia->second.motion != JPH::EMotionType::Dynamic &&
                (!other || other->motion != JPH::EMotionType::Dynamic))
                resolved = false;
            auto it = joints_.find(e.bits());
            if (!resolved) {
                if (it != joints_.end()) {
                    destroy_joint(it->second);
                    joints_.erase(it);
                }
                return;
            }
            const JPH::BodyID a = ia->second.id, b = other ? other->id : JPH::BodyID();
            if (it != joints_.end()) {
                Joint& j = it->second;
                JointComponent x = j.comp;
                x.motor = comp.motor;
                x.motor_speed = comp.motor_speed;
                x.motor_force = comp.motor_force;
                if (!j.c && !j.broken) { // a body was rebuilt
                    joints_.erase(it);
                    it = joints_.end();
                } else if (j.a != a || j.b != b || !(x == comp)) {
                    destroy_joint(j);
                    joints_.erase(it);
                    it = joints_.end();
                } else if (!(j.comp == comp)) {
                    j.comp = comp;
                    apply_motor(j);
                }
            }
            if (it == joints_.end()) {
                Joint j;
                j.comp = comp;
                j.a = a;
                j.b = b;
                create_joint(scene, e, ia->second, other, j);
                it = joints_.emplace(e.bits(), std::move(j)).first;
            }
            it->second.seen = generation_;
        });
        for (auto it = joints_.begin(); it != joints_.end();) {
            if (it->second.seen != generation_) {
                destroy_joint(it->second);
                it = joints_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void create_joint(scene::Scene& scene, Entity e, const Entry& body, const Entry* other, Joint& j) {
        const JointComponent& c = j.comp;
        if (c.broken) { // loaded or set broken: no constraint, and the pieces collide (ADR-1301)
            j.broken = true;
            return;
        }
        const math::Mat4 m = scene.world_matrix(e);
        const math::Vec3 anchor = m.transform_point(c.anchor);
        math::Vec3 axis = m.transform_point(c.axis) - m.transform_point({});
        axis = math::length(axis) > 1e-6f ? math::normalize(axis) : math::Vec3{0, 1, 0};
        // Any unit vector perpendicular to the axis.
        const math::Vec3 helper = std::abs(axis.y) < 0.9f ? math::Vec3{0, 1, 0} : math::Vec3{1, 0, 0};
        const math::Vec3 normal = math::normalize(math::cross(axis, helper));
        const JPH::RVec3 p = to_jolt_r(anchor);
        const JPH::Vec3 ax = to_jolt(axis), nx = to_jolt(normal);
        JPH::Ref<JPH::TwoBodyConstraintSettings> settings;
        switch (c.type) {
        case JointComponent::Type::Fixed: {
            auto* s = new JPH::FixedConstraintSettings();
            s->mAutoDetectPoint = true;
            settings = s;
            break;
        }
        case JointComponent::Type::Point: {
            auto* s = new JPH::PointConstraintSettings();
            s->mPoint1 = s->mPoint2 = p;
            settings = s;
            break;
        }
        case JointComponent::Type::Hinge: {
            auto* s = new JPH::HingeConstraintSettings();
            s->mPoint1 = s->mPoint2 = p;
            s->mHingeAxis1 = s->mHingeAxis2 = ax;
            s->mNormalAxis1 = s->mNormalAxis2 = nx;
            if (c.limits) {
                s->mLimitsMin = JPH::DegreesToRadians(std::clamp(std::min(c.min_limit, c.max_limit), -180.0f, 0.0f));
                s->mLimitsMax = JPH::DegreesToRadians(std::clamp(std::max(c.min_limit, c.max_limit), 0.0f, 180.0f));
            }
            s->mMotorSettings.SetTorqueLimit(std::max(0.0f, c.motor_force));
            settings = s;
            break;
        }
        case JointComponent::Type::Slider: {
            auto* s = new JPH::SliderConstraintSettings();
            s->mPoint1 = s->mPoint2 = p;
            s->SetSliderAxis(ax);
            if (c.limits) {
                s->mLimitsMin = std::min(0.0f, std::min(c.min_limit, c.max_limit));
                s->mLimitsMax = std::max(0.0f, std::max(c.min_limit, c.max_limit));
            }
            s->mMotorSettings.SetForceLimit(std::max(0.0f, c.motor_force));
            settings = s;
            break;
        }
        case JointComponent::Type::Distance: {
            auto* s = new JPH::DistanceConstraintSettings();
            const math::Vec3 p1 = other ? scene.world_matrix(scene.find(c.connected)).transform_point(c.connected_anchor)
                                        : c.connected_anchor;
            s->mPoint1 = to_jolt_r(p1);
            s->mPoint2 = p;
            if (c.limits) {
                s->mMinDistance = std::max(0.0f, std::min(c.min_limit, c.max_limit));
                s->mMaxDistance = std::max(s->mMinDistance, std::max(c.min_limit, c.max_limit));
            }
            settings = s;
            break;
        }
        }
        auto& bi = system_->GetBodyInterface();
        // Body 1 is the connected body (or the world) and body 2 this entity, so slider positions and hinge
        // angles measure this entity's motion relative to what it is attached to.
        JPH::TwoBodyConstraint* constraint = bi.CreateConstraint(settings, other ? other->id : JPH::BodyID(), body.id);
        if (!constraint) return;
        j.c = constraint;
        system_->AddConstraint(constraint);
        if (c.type == JointComponent::Type::Distance) {
            const auto* s = static_cast<const JPH::DistanceConstraintSettings*>(settings.GetPtr());
            j.local1 = JPH::Vec3(constraint->GetBody1()->GetWorldTransform().Inversed() * s->mPoint1);
            j.local2 = JPH::Vec3(constraint->GetBody2()->GetWorldTransform().Inversed() * s->mPoint2);
        }
        if (other && !c.collide_connected) {
            j.pair = JointPairFilter::key(body.group, other->group);
            group_filter_->add(j.pair);
        }
        apply_motor(j);
        bi.ActivateConstraint(constraint);
    }

    void apply_motor(Joint& j) {
        if (!j.c || j.broken) return;
        const JointComponent& c = j.comp;
        const JPH::EMotorState state = c.motor ? JPH::EMotorState::Velocity : JPH::EMotorState::Off;
        if (c.type == JointComponent::Type::Hinge) {
            auto* h = static_cast<JPH::HingeConstraint*>(j.c.GetPtr());
            h->GetMotorSettings().SetTorqueLimit(std::max(0.0f, c.motor_force));
            h->SetMotorState(state);
            h->SetTargetAngularVelocity(JPH::DegreesToRadians(c.motor_speed));
        } else if (c.type == JointComponent::Type::Slider) {
            auto* s = static_cast<JPH::SliderConstraint*>(j.c.GetPtr());
            s->GetMotorSettings().SetForceLimit(std::max(0.0f, c.motor_force));
            s->SetMotorState(state);
            s->SetTargetVelocity(c.motor_speed);
        } else {
            return;
        }
        system_->GetBodyInterface().ActivateConstraint(j.c);
    }

    void destroy_joint(Joint& j) {
        if (j.pair) group_filter_->remove(j.pair);
        j.pair = 0;
        if (j.c) system_->RemoveConstraint(j.c);
        j.c = nullptr;
    }

    // A joint that broke this step records it in its component, so a save or checkpoint taken now
    // keeps it broken; j.comp already matches, so the next sync does not rebuild it (ADR-1301).
    void write_broken_joints(scene::Scene& scene) {
        for (auto& [key, j] : joints_) {
            if (!j.write_broken) continue;
            j.write_broken = false;
            const Entity e{static_cast<std::uint32_t>(key), static_cast<std::uint32_t>(key >> 32)};
            if (!scene.world().alive(e)) continue;
            if (auto* comp = scene.world().get<JointComponent>(e)) comp->broken = true;
        }
    }

    // Reaction magnitude of the last step (N, or N*m for rotation-only reactions) and breaking.
    void check_joints(float dt) {
        if (joints_.empty() || dt <= 0) return;
        const auto len2 = [](const JPH::Vector<2>& v) { return std::sqrt(v[0] * v[0] + v[1] * v[1]); };
        for (auto& [key, j] : joints_) {
            if (!j.c || j.broken) continue;
            float linear = 0, angular = 0;
            switch (j.comp.type) {
            case JointComponent::Type::Fixed: {
                const auto* c = static_cast<const JPH::FixedConstraint*>(j.c.GetPtr());
                linear = c->GetTotalLambdaPosition().Length();
                angular = c->GetTotalLambdaRotation().Length();
                break;
            }
            case JointComponent::Type::Point:
                linear = static_cast<const JPH::PointConstraint*>(j.c.GetPtr())->GetTotalLambdaPosition().Length();
                break;
            case JointComponent::Type::Hinge: {
                const auto* c = static_cast<const JPH::HingeConstraint*>(j.c.GetPtr());
                linear = c->GetTotalLambdaPosition().Length();
                angular = len2(c->GetTotalLambdaRotation()) + std::abs(c->GetTotalLambdaRotationLimits());
                break;
            }
            case JointComponent::Type::Slider: {
                const auto* c = static_cast<const JPH::SliderConstraint*>(j.c.GetPtr());
                linear = len2(c->GetTotalLambdaPosition()) + std::abs(c->GetTotalLambdaPositionLimits());
                angular = c->GetTotalLambdaRotation().Length();
                break;
            }
            case JointComponent::Type::Distance:
                linear = std::abs(static_cast<const JPH::DistanceConstraint*>(j.c.GetPtr())->GetTotalLambdaPosition());
                break;
            }
            // Lambdas are impulses accumulated over the step.
            j.force = std::max(linear, angular) / dt;
            if (j.comp.break_force > 0 && j.force > j.comp.break_force) {
                j.c->SetEnabled(false);
                j.broken = true;
                j.comp.broken = true;
                j.write_broken = true;
                if (j.pair) group_filter_->remove(j.pair); // broken pieces collide again
                j.pair = 0;
                system_->GetBodyInterface().ActivateConstraint(j.c);
            }
        }
    }


    // ---- cloth (ADR-0205) ----------------------------------------------------------------------
    struct ClothEntry {
        ClothComponent comp;
        ClothGrid grid;
        JPH::BodyID id;
        JPH::RefConst<JPH::SoftBodySharedSettings> shared;
        Pose pose;                       // entity pose the pins were last driven to
        std::vector<math::Vec3> local;   // scratch: particles in entity space
        std::vector<math::Vec3> normals; // scratch for cloth_mesh
        // Self-collision (ADR-1284): scaled rest positions and particles moved last step.
        std::vector<math::Vec3> self_rest;
        math::Vec3 self_scale{0, 0, 0};
        std::uint32_t self_contacts{0};
        std::string reason;
        std::uint64_t seen{0};
        bool wrote{false};
    };

    static math::Vec3 apply_pose(const Pose& p, math::Vec3 v) { return p.position + p.rotation.rotate(v * p.scale); }
    static math::Vec3 inverse_pose(const Pose& p, math::Vec3 w) {
        const math::Vec3 l = p.rotation.conjugate().rotate(w - p.position);
        const auto safe = [](float s) { return std::abs(s) > 1e-8f ? s : 1e-8f; };
        return {l.x / safe(p.scale.x), l.y / safe(p.scale.y), l.z / safe(p.scale.z)};
    }

    // Identical sheets (a street of flags) share one constraint set: only the scale differs per
    // instance, so the key includes it.
    JPH::RefConst<JPH::SoftBodySharedSettings> cloth_shared(const ClothComponent& c, const ClothGrid& g, math::Vec3 scale) {
        std::uint64_t h = 1469598103934665603ull;
        const auto mix = [&](const void* p, std::size_t n) {
            const auto* b = static_cast<const unsigned char*>(p);
            for (std::size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
        };
        mix(&c.size, sizeof c.size);
        mix(&c.segments_x, sizeof c.segments_x);
        mix(&c.segments_y, sizeof c.segments_y);
        mix(&c.pin, sizeof c.pin);
        mix(&c.mass, sizeof c.mass);
        mix(&c.stretch_compliance, sizeof c.stretch_compliance);
        mix(&c.shear_compliance, sizeof c.shear_compliance);
        mix(&c.bend_compliance, sizeof c.bend_compliance);
        mix(&scale, sizeof scale);
        if (auto it = cloth_settings_.find(h); it != cloth_settings_.end()) return it->second;
        JPH::Ref<JPH::SoftBodySharedSettings> s = new JPH::SoftBodySharedSettings();
        const std::size_t n = g.rest.size();
        const float free_particles = static_cast<float>(std::max<std::size_t>(1, n - g.pinned_count));
        const float inv_mass = free_particles / std::max(c.mass, 1e-4f);
        s->mVertices.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            const math::Vec3 p = g.rest[i] * scale; // rotation is applied by the body
            s->mVertices.emplace_back(JPH::Float3(p.x, p.y, p.z), JPH::Float3(0, 0, 0), g.pinned[i] ? 0.0f : inv_mass);
        }
        for (std::size_t t = 0; t + 2 < g.indices.size(); t += 3)
            s->AddFace(JPH::SoftBodySharedSettings::Face(g.indices[t], g.indices[t + 1], g.indices[t + 2]));
        const float bend = c.bend_compliance > 1e6f ? FLT_MAX : std::max(0.0f, c.bend_compliance);
        const JPH::SoftBodySharedSettings::VertexAttributes attr(
            std::max(0.0f, c.stretch_compliance), std::max(0.0f, c.shear_compliance), bend,
            g.pinned_count > 0 ? JPH::SoftBodySharedSettings::ELRAType::EuclideanDistance : JPH::SoftBodySharedSettings::ELRAType::None,
            1.02f);
        s->CreateConstraints(&attr, 1, JPH::SoftBodySharedSettings::EBendType::Distance);
        s->Optimize();
        cloth_settings_.emplace(h, s);
        return s;
    }

    void sync_cloths(scene::Scene& scene, float dt) {
        auto& ecs = scene.world();
        auto& bi = system_->GetBodyInterface();
        ecs.each<ClothComponent>([&](Entity e, ClothComponent& comp) {
            ClothEntry& c = cloths_[e.bits()];
            c.seen = generation_;
            const Pose pose = world_pose(scene, e);
            const bool rebuild = c.id.IsInvalid() || !cloth_same_shape(c.comp, comp) || !nearly_equal(c.pose.scale, pose.scale, 1e-4f);
            if (rebuild) {
                destroy_cloth(c);
                c.comp = comp;
                if (!cloth_grid(comp, c.grid)) {
                    if (c.reason.empty()) GAMUT_LOG_WARN("physics", "entity {}: cloth size must be positive; not simulated", e.index);
                    c.reason = "size must be positive";
                    return;
                }
                c.reason.clear();
                c.shared = cloth_shared(comp, c.grid, pose.scale);
                JPH::SoftBodyCreationSettings cs(c.shared, to_jolt_r(pose.position), to_jolt(pose.rotation),
                                                 make_layer(std::min<std::uint32_t>(comp.layer, 15u), comp.mask, true));
                cs.mNumIterations = std::clamp<std::uint32_t>(comp.iterations, 1u, 64u);
                cs.mLinearDamping = std::max(0.0f, comp.damping);
                cs.mFriction = std::max(0.0f, comp.friction);
                cs.mGravityFactor = comp.gravity_scale;
                cs.mVertexRadius = std::max(0.0f, comp.thickness);
                cs.mUpdatePosition = c.grid.pinned_count == 0; // pinned sheets hang from the entity
                cs.mFacesDoubleSided = true;
                cs.mUserData = encode(e);
                c.id = bi.CreateAndAddSoftBody(cs, JPH::EActivation::Activate);
                if (c.id.IsInvalid()) {
                    c.reason = "too many bodies";
                    GAMUT_LOG_WARN("physics", "entity {}: cloth could not be created (max_bodies reached)", e.index);
                    return;
                }
                c.pose = pose;
                c.wrote = false;
                if (!ecs.get<scene::MeshRendererComponent>(e) && warned_cloth_.insert(e.bits()).second)
                    GAMUT_LOG_WARN("physics", "entity {}: cloth has no MeshRenderer, so it is simulated but not drawn", e.index);
                return;
            }
            // Live-tunable fields.
            if (!(c.comp == comp)) {
                if (JPH::BodyLockWrite lock(system_->GetBodyLockInterface(), c.id); lock.Succeeded()) {
                    JPH::Body& body = lock.GetBody();
                    auto* mp = static_cast<JPH::SoftBodyMotionProperties*>(body.GetMotionProperties());
                    mp->SetNumIterations(std::clamp<std::uint32_t>(comp.iterations, 1u, 64u));
                    mp->SetLinearDamping(std::max(0.0f, comp.damping));
                    mp->SetGravityFactor(comp.gravity_scale);
                    body.SetFriction(std::max(0.0f, comp.friction));
                }
                const bool wake = comp.wind != c.comp.wind || comp.gravity_scale != c.comp.gravity_scale;
                c.comp = comp;
                if (wake) bi.ActivateBody(c.id);
            }
            (void)dt;
        });
        for (auto it = cloths_.begin(); it != cloths_.end();) {
            if (it->second.seen != generation_) {
                destroy_cloth(it->second);
                it = cloths_.erase(it);
            } else {
                ++it;
            }
        }
        if (cloth_settings_.size() > 64) {
            for (auto it = cloth_settings_.begin(); it != cloth_settings_.end();)
                it = it->second->GetRefCount() <= 1 ? cloth_settings_.erase(it) : std::next(it);
        }
    }

    void destroy_cloth(ClothEntry& c) {
        if (c.id.IsInvalid()) return;
        auto& bi = system_->GetBodyInterface();
        bi.RemoveBody(c.id);
        bi.DestroyBody(c.id);
        c.id = JPH::BodyID();
        c.shared = nullptr;
    }

    // Smooth value noise in [-1, 1] for gusts: deterministic in time and position.
    static float gust(float t, float x) {
        return 0.55f * std::sin(t * 1.7f + x * 0.9f) + 0.3f * std::sin(t * 4.3f + x * 2.3f + 1.3f) +
               0.15f * std::sin(t * 9.1f - x * 3.7f + 2.1f);
    }

    // Before the solver: pinned particles follow the entity, wind pushes the faces.
    void drive_cloths(scene::Scene& scene, float dt) {
        if (cloths_.empty() || dt <= 0) return;
        GAMUT_PROFILE_SCOPE("physics.cloth_drive");
        auto& bi = system_->GetBodyInterface();
        const float time = static_cast<float>(steps_) * dt;
        for (auto& [key, c] : cloths_) {
            if (c.id.IsInvalid()) continue;
            const Entity e = entity_of(key);
            if (!scene.world().alive(e)) continue;
            const Pose pose = world_pose(scene, e);
            const bool moved = !nearly_equal(pose.position, c.pose.position) || !nearly_equal(pose.rotation, c.pose.rotation);
            const bool windy = c.comp.wind_drag > 0 && math::dot(c.comp.wind, c.comp.wind) > 1e-8f;
            if (moved || windy) bi.ActivateBody(c.id);
            if (!bi.IsActive(c.id)) continue;
            JPH::BodyLockWrite lock(system_->GetBodyLockInterface(), c.id);
            if (!lock.Succeeded()) continue;
            JPH::Body& body = lock.GetBody();
            auto* mp = static_cast<JPH::SoftBodyMotionProperties*>(body.GetMotionProperties());
            auto& verts = mp->GetVertices();
            const math::Vec3 com = from_jolt(body.GetCenterOfMassPosition());
            const math::Quat body_rot = from_jolt(body.GetRotation());
            const math::Quat inv_body = body_rot.conjugate();
            const float inv_dt = 1.0f / dt;
            if (c.grid.pinned_count > 0) {
                for (std::size_t i = 0; i < verts.size() && i < c.grid.pinned.size(); ++i) {
                    if (!c.grid.pinned[i]) continue;
                    const math::Vec3 target = inv_body.rotate(apply_pose(pose, c.grid.rest[i]) - com);
                    const math::Vec3 cur = from_jolt(verts[i].mPosition);
                    const math::Vec3 delta = target - cur;
                    // Large jumps are teleports: snap instead of flinging the sheet.
                    if (math::dot(delta, delta) > 1.0f) {
                        verts[i].mPosition = to_jolt(target);
                        verts[i].mPreviousPosition = verts[i].mPosition;
                        verts[i].mVelocity = JPH::Vec3::sZero();
                    } else {
                        verts[i].mVelocity = to_jolt(delta * inv_dt);
                    }
                }
            }
            if (windy) {
                // Per-face aerodynamic force F = 1/2 rho Cd A (v_rel . n) |v_rel| n, shared by its corners.
                constexpr float kAirDensity = 1.225f;
                const math::Vec3 wind = inv_body.rotate(c.comp.wind);
                const float wind_speed = math::length(wind);
                const float turb = std::clamp(c.comp.turbulence, 0.0f, 1.0f);
                // Flutter: a cross-wind component, so a sheet edge-on to the wind (a flag along its
                // pole's wind) still leaves its plane as real ones do.
                math::Vec3 side = math::cross(wind, math::Vec3{0, 1, 0});
                if (math::dot(side, side) < 1e-8f) side = math::cross(wind, math::Vec3{1, 0, 0});
                side = math::normalize(side) * (wind_speed * 0.25f * turb);
                const auto& faces = mp->GetFaces();
                for (const auto& f : faces) {
                    auto& a = verts[f.mVertex[0]];
                    auto& b = verts[f.mVertex[1]];
                    auto& d = verts[f.mVertex[2]];
                    const math::Vec3 pa = from_jolt(a.mPosition), pb = from_jolt(b.mPosition), pd = from_jolt(d.mPosition);
                    const math::Vec3 n2 = math::cross(pb - pa, pd - pa); // 2 * area * normal
                    const float n2l = math::length(n2);
                    if (n2l < 1e-10f) continue;
                    const math::Vec3 nrm = n2 / n2l;
                    const math::Vec3 centre = (pa + pb + pd) * (1.0f / 3.0f) + com;
                    const float g = 1.0f + turb * gust(time, centre.x * 0.37f + centre.z * 0.21f + centre.y * 0.11f);
                    const math::Vec3 vel = from_jolt((a.mVelocity + b.mVelocity + d.mVelocity) / 3.0f);
                    const float flutter = gust(time * 1.9f + 3.7f, centre.x * 0.53f - centre.z * 0.47f);
                    const math::Vec3 rel = wind * g + side * flutter - vel;
                    const float vn = math::dot(rel, nrm);
                    const float rl = math::length(rel);
                    if (rl < 1e-6f || wind_speed < 1e-6f) continue;
                    const math::Vec3 force = nrm * (0.5f * kAirDensity * c.comp.wind_drag * (0.5f * n2l) * vn * rl);
                    const JPH::Vec3 dv = to_jolt(force * (dt / 3.0f));
                    a.mVelocity += dv * a.mInvMass;
                    b.mVelocity += dv * b.mInvMass;
                    d.mVelocity += dv * d.mInvMass;
                }
            }
            c.pose = pose;
        }
    }

    // After the solver (ADR-1284): the particles of every sheet with self_collision, in world
    // space, are pushed apart from each other: within one sheet (beyond its constraint
    // neighbourhood) and between sheets. Sleeping sheets take part as obstacles and wake when moved.
    void self_collide_cloths(float dt) {
        if (cloths_.empty() || dt <= 0) return;
        GAMUT_PROFILE_SCOPE("physics.cloth_self");
        const auto& bi = system_->GetBodyInterfaceNoLock();
        self_list_.clear();
        bool any_active = false;
        for (auto& [key, c] : cloths_) {
            c.self_contacts = 0;
            if (c.id.IsInvalid() || !c.comp.self_collision) continue;
            self_list_.emplace_back(key, &c);
            any_active = any_active || bi.IsActive(c.id);
        }
        if (!any_active) return;
        // Map order is not deterministic; the pass order changes results, so sort by entity.
        std::sort(self_list_.begin(), self_list_.end(),
                  [](const auto& x, const auto& y) { return x.first < y.first; });
        ClothParticles& p = self_particles_;
        p.clear();
        const JPH::BodyLockInterfaceNoLock& locks = system_->GetBodyLockInterfaceNoLock();
        for (std::uint32_t owner = 0; owner < self_list_.size(); ++owner) {
            ClothEntry& c = *self_list_[owner].second;
            if (c.self_rest.size() != c.grid.rest.size() || !nearly_equal(c.self_scale, c.pose.scale, 1e-6f)) {
                c.self_rest.resize(c.grid.rest.size());
                for (std::size_t i = 0; i < c.grid.rest.size(); ++i)
                    c.self_rest[i] = c.grid.rest[i] * c.pose.scale;
                c.self_scale = c.pose.scale;
            }
            const float spacing = cloth_spacing(c.comp, c.pose.scale);
            const float dist =
                c.comp.self_distance > 0 && std::isfinite(c.comp.self_distance) ? c.comp.self_distance : spacing;
            JPH::BodyLockRead lock(locks, c.id);
            if (!lock.Succeeded()) continue;
            const JPH::Body& body = lock.GetBody();
            const auto* mp = static_cast<const JPH::SoftBodyMotionProperties*>(body.GetMotionProperties());
            const JPH::Vec3 com(body.GetCenterOfMassPosition());
            const JPH::Quat rot = body.GetRotation();
            const auto& verts = mp->GetVertices();
            const std::size_t n = std::min(verts.size(), c.self_rest.size());
            for (std::size_t i = 0; i < n; ++i) {
                p.rest.push_back(c.self_rest[i]);
                p.pos.push_back(from_jolt(com + rot * verts[i].mPosition));
                p.vel.push_back(from_jolt(rot * verts[i].mVelocity));
                p.pinned.push_back(i < c.grid.pinned.size() ? c.grid.pinned[i] : 0);
                p.owner.push_back(owner);
                p.radius.push_back(0.5f * std::max(dist, 0.0f));
            }
        }
        self_before_ = p.pos;
        // Two passes: one push can move a particle into a third; the second settles most.
        if (cloth_self_collide(p, self_scratch_) + cloth_self_collide(p, self_scratch_) == 0) return;
        std::size_t at = 0;
        auto& bodies = system_->GetBodyInterfaceNoLock();
        for (std::uint32_t owner = 0; owner < self_list_.size(); ++owner) {
            ClothEntry& c = *self_list_[owner].second;
            const std::size_t first = at;
            while (at < p.owner.size() && p.owner[at] == owner) ++at;
            std::uint32_t moved = 0;
            for (std::size_t i = first; i < at; ++i) moved += !(p.pos[i] == self_before_[i]);
            if (moved == 0) continue;
            c.self_contacts = moved;
            {
                JPH::BodyLockWrite lock(locks, c.id);
                if (!lock.Succeeded()) continue;
                JPH::Body& body = lock.GetBody();
                auto* mp = static_cast<JPH::SoftBodyMotionProperties*>(body.GetMotionProperties());
                const JPH::Vec3 com(body.GetCenterOfMassPosition());
                const JPH::Quat inv = body.GetRotation().Conjugated();
                auto& verts = mp->GetVertices();
                for (std::size_t i = first; i < at && i - first < verts.size(); ++i) {
                    verts[i - first].mPosition = inv * (to_jolt(p.pos[i]) - com);
                    verts[i - first].mVelocity = inv * to_jolt(p.vel[i]);
                }
            }
            if (!bodies.IsActive(c.id)) bodies.ActivateBody(c.id);
        }
    }

    // After the solver: the simulated surface becomes the entity's mesh (entity-local space).
    void write_cloths(scene::Scene& scene) {
        if (cloths_.empty()) return;
        GAMUT_PROFILE_SCOPE("physics.cloth_write");
        auto& bi = system_->GetBodyInterface();
        for (auto& [key, c] : cloths_) {
            if (c.id.IsInvalid()) continue;
            const Entity e = entity_of(key);
            if (!scene.world().alive(e)) continue;
            if (c.wrote && !bi.IsActive(c.id)) continue; // asleep: the last mesh is still exact
            {
                JPH::BodyLockRead lock(system_->GetBodyLockInterface(), c.id);
                if (!lock.Succeeded()) continue;
                const JPH::Body& body = lock.GetBody();
                const auto* mp = static_cast<const JPH::SoftBodyMotionProperties*>(body.GetMotionProperties());
                const auto& verts = mp->GetVertices();
                const math::Vec3 com = from_jolt(body.GetCenterOfMassPosition());
                const math::Quat rot = from_jolt(body.GetRotation());
                c.local.resize(verts.size());
                for (std::size_t i = 0; i < verts.size(); ++i)
                    c.local[i] = inverse_pose(c.pose, com + rot.rotate(from_jolt(verts[i].mPosition)));
            }
            auto mesh = cloth_mesh(c.grid, c.local, c.comp.double_sided, c.normals);
            if (!mesh) continue;
            if (auto* pm = scene.world().get<scene::ProceduralMeshComponent>(e)) pm->mesh = std::move(mesh);
            else scene.world().add<scene::ProceduralMeshComponent>(e, scene::ProceduralMeshComponent{std::move(mesh)});
            c.wrote = true;
        }
    }

    ClothState cloth_state(Entity e) const override {
        ClothState s;
        const auto it = cloths_.find(e.bits());
        if (it == cloths_.end()) {
            s.reason = "no Cloth component seen by the physics world";
            return s;
        }
        const ClothEntry& c = it->second;
        s.reason = c.reason;
        if (c.id.IsInvalid()) return s;
        s.simulated = true;
        s.particles = static_cast<std::uint32_t>(c.grid.rest.size());
        s.pinned = c.grid.pinned_count;
        s.sleeping = !system_->GetBodyInterface().IsActive(c.id);
        s.self_contacts = c.self_contacts;
        return s;
    }

    void add_cloth_impulse(Entity e, math::Vec3 point, math::Vec3 velocity, float radius) override {
        const auto it = cloths_.find(e.bits());
        if (it == cloths_.end() || it->second.id.IsInvalid() || radius <= 0) return;
        system_->GetBodyInterface().ActivateBody(it->second.id);
        JPH::BodyLockWrite lock(system_->GetBodyLockInterface(), it->second.id);
        if (!lock.Succeeded()) return;
        JPH::Body& body = lock.GetBody();
        auto* mp = static_cast<JPH::SoftBodyMotionProperties*>(body.GetMotionProperties());
        const math::Vec3 com = from_jolt(body.GetCenterOfMassPosition());
        const math::Quat inv = from_jolt(body.GetRotation()).conjugate();
        const math::Vec3 local_point = inv.rotate(point - com);
        const JPH::Vec3 dv = to_jolt(inv.rotate(velocity));
        for (auto& v : mp->GetVertices()) {
            if (v.mInvMass <= 0) continue;
            const float d = math::length(from_jolt(v.mPosition) - local_point);
            if (d < radius) v.mVelocity += dv * (1.0f - d / radius);
        }
    }

    std::vector<Entity> overlap(const JPH::Shape& shape, JPH::RMat44Arg xf, std::uint32_t mask) const {
        JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> hits;
        JPH::CollideShapeSettings cs;
        const QueryLayerFilter lf(mask);
        const QueryBodyFilter bf{JPH::BodyID()};
        system_->GetNarrowPhaseQuery().CollideShape(&shape, JPH::Vec3::sOne(), xf, cs, JPH::RVec3::sZero(), hits, {}, lf,
                                                    bf);
        std::vector<Entity> out;
        std::unordered_set<std::uint32_t> seen;
        const auto& bi = system_->GetBodyInterface();
        for (const auto& h : hits.mHits) {
            if (!seen.insert(h.mBodyID2.GetIndexAndSequenceNumber()).second) continue;
            const Entity e = decode(bi.GetUserData(h.mBodyID2));
            if (!e.is_null()) out.push_back(e);
        }
        std::sort(out.begin(), out.end(), [](Entity a, Entity b) { return a.bits() < b.bits(); });
        return out;
    }

    PhysicsSettings settings_;
    BroadPhaseLayers bp_layers_;
    ObjectVsBroadPhase obj_vs_bp_;
    LayerPairs pairs_;
    std::unique_ptr<JPH::TempAllocatorImpl> temp_;
    std::unique_ptr<JPH::JobSystem> jobs_;
    std::unique_ptr<JPH::PhysicsSystem> system_;
    std::unique_ptr<Contacts> contacts_;
    std::unordered_map<std::uint64_t, Entry> bodies_;
    std::unordered_map<std::uint64_t, Field> fields_;
    std::uint64_t field_builds_{0}, field_updates_{0};
    std::unordered_map<std::uint64_t, Character> chars_;
    std::unordered_map<std::uint64_t, Joint> joints_;
    std::unordered_map<std::uint64_t, Vehicle> vehicles_;
    std::unordered_map<std::uint64_t, VehicleInput> vehicle_inputs_; // survives vehicle rebuilds
    std::unordered_set<std::uint64_t> warned_vehicle_;
    std::unordered_map<std::uint64_t, RagdollEntry> ragdolls_;
    std::unordered_map<std::uint64_t, std::pair<std::uint64_t, std::size_t>> ragdoll_bones_; // bone -> (root, index)
    std::unordered_set<std::uint64_t> warned_ragdoll_;
    std::unordered_map<std::uint64_t, ClothEntry> cloths_;
    // Cloth self-collision scratch (ADR-1284).
    std::vector<std::pair<std::uint64_t, ClothEntry*>> self_list_;
    ClothParticles self_particles_;
    std::vector<math::Vec3> self_before_;
    ClothSelfScratch self_scratch_;
    std::unordered_map<std::uint64_t, JPH::RefConst<JPH::SoftBodySharedSettings>> cloth_settings_;
    std::unordered_set<std::uint64_t> warned_cloth_;
    JPH::Ref<JointPairFilter> group_filter_;
    JPH::CollisionGroup::GroupID next_group_{0};
    std::uint64_t generation_{0};
    std::uint64_t steps_{0};
    std::uint32_t contacts_last_{0};
    double last_ms_{0};
    bool warned_{false};
    CollisionMeshCache* meshes_{nullptr};
    std::unordered_map<const CollisionMesh*, MeshShapes> shape_cache_;
    std::unordered_set<std::uint64_t> warned_mesh_;
    std::unordered_set<const CollisionMesh*> warned_dynamic_mesh_;
    std::uint64_t mesh_shapes_built_{0};
    std::vector<std::shared_ptr<ShapeBuild>> in_flight_; // background shape builds (see wait_for_shape_builds)
};

} // namespace

std::unique_ptr<World3D> World3D::create(const PhysicsSettings& settings, CollisionMeshCache* meshes) {
    return std::make_unique<JoltWorld>(settings, meshes);
}

} // namespace gamut::physics::detail
