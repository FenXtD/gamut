// SPDX-License-Identifier: Apache-2.0
#include "gamut/navigation/navigation.hpp"

#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"

#include <DetourCommon.h>
#include <DetourCrowd.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>
#include <DetourNavMeshQuery.h>
#include <Recast.h>
#include <RecastAlloc.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <thread>
#include <chrono>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <future>
#include <limits>
#include <optional>
#include <string>
#include <mutex>
#include <numbers>
#include <random>
#include <unordered_map>

// dtCrowd::removeAgent leaves the slot's off-mesh animation running (Detour 1.6.0 resets it only
// when a crossing ends), so the next agent added to that slot was dragged along the old link and
// had its velocity zeroed, stopping it short of its goal. dtCrowd keeps the animations private;
// this explicit instantiation reaches them through a member pointer (access checks do not apply to
// explicit instantiations), so remove_from_crowd can clear the slot first.
namespace {
dtCrowdAgentAnimation* dtCrowd::*crowd_anims();
template <dtCrowdAgentAnimation* dtCrowd::*Member>
struct CrowdAnimsAccess {
    friend dtCrowdAgentAnimation* dtCrowd::*crowd_anims() { return Member; }
};
template struct CrowdAnimsAccess<&dtCrowd::m_agentAnims>;
} // namespace

namespace gamut::navigation {

using scene::Scene;

namespace {

constexpr int kMaxPathPolys = 512;
constexpr float kPi = std::numbers::pi_v<float>;
constexpr unsigned short kWalkFlag = 0x01;

// ---- geometry collection ---------------------------------------------------------------------------

math::Vec3 vec_at(const std::vector<float>& v, int i) {
    const auto k = static_cast<std::size_t>(i) * 3;
    return {v[k], v[k + 1], v[k + 2]};
}

struct Geometry {
    std::vector<float> verts;
    std::vector<int> tris;
    float bmin[3]{FLT_MAX, FLT_MAX, FLT_MAX};
    float bmax[3]{-FLT_MAX, -FLT_MAX, -FLT_MAX};

    int vertex(math::Vec3 p) {
        verts.insert(verts.end(), {p.x, p.y, p.z});
        bmin[0] = std::min(bmin[0], p.x), bmin[1] = std::min(bmin[1], p.y), bmin[2] = std::min(bmin[2], p.z);
        bmax[0] = std::max(bmax[0], p.x), bmax[1] = std::max(bmax[1], p.y), bmax[2] = std::max(bmax[2], p.z);
        return static_cast<int>(verts.size() / 3 - 1);
    }
    // World-space triangle wound so its normal points away from the (convex) shape's center;
    // Recast treats triangles whose normal points up as walkable.
    void triangle(math::Vec3 a, math::Vec3 b, math::Vec3 c, math::Vec3 center) {
        const math::Vec3 n = math::cross(b - a, c - a);
        if (math::length(n) < 1e-9f) return;
        const float side = math::dot(n, (a + b + c) * (1.0f / 3.0f) - center);
        const bool flip = std::fabs(side) < 1e-7f ? n.y < 0 : side < 0;
        if (flip) std::swap(b, c);
        tris.insert(tris.end(), {vertex(a), vertex(b), vertex(c)});
    }
    [[nodiscard]] int triangle_count() const { return static_cast<int>(tris.size() / 3); }

    // One contributing collider or height field: its triangles, bounds and a content hash, so a
    // tiled build can tell which tiles a change touches.
    struct Source {
        std::uint64_t hash{0};
        float bmin[3]{FLT_MAX, FLT_MAX, FLT_MAX};
        float bmax[3]{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    };
    std::vector<Source> sources;
    // NavLink off-mesh connections (ADR-0417), world space.
    struct Link {
        float a[3], b[3];
        float radius{0.5f};
        bool bidirectional{true};
        std::uint64_t hash{0};
        float cost{1.0f};                    // ADR-1236: travel cost multiplier, >= 1
        unsigned char area{RC_WALKABLE_AREA}; // its Detour area id once the costs are numbered
    };
    std::vector<Link> links;
    // NavArea volumes (ADR-1229): footprint outlines (x, y, z triples; y unused) in the order they
    // are marked, so later ones win where they overlap.
    struct Area {
        std::vector<float> verts;
        float hmin{0}, hmax{0};
        unsigned char id{RC_WALKABLE_AREA};
        float bmin[2]{0, 0}, bmax[2]{0, 0}; // XZ
        std::uint64_t hash{0};
    };
    std::vector<Area> areas;
    // NavObstacle footprints (ADR-2604), grown by the agent radius, marked RC_NULL_AREA after the
    // tile's cached heightfield, so moving one re-cooks its tiles without rasterising them again.
    std::vector<Area> obstacles;
    // Travel cost per Detour area id; 1 everywhere except the ids NavArea volumes use.
    std::array<float, 64> area_costs = [] {
        std::array<float, 64> a{};
        a.fill(1.0f);
        return a;
    }();
    std::size_t source_vert_begin{0};
    void begin_source() { source_vert_begin = verts.size(); }
    void end_source() {
        if (verts.size() == source_vert_begin) return;
        Source src;
        std::uint64_t h = 1469598103934665603ull;
        for (std::size_t i = source_vert_begin; i < verts.size(); ++i) {
            std::uint32_t bits;
            std::memcpy(&bits, &verts[i], sizeof bits);
            for (int k = 0; k < 4; ++k) h = (h ^ ((bits >> (8 * k)) & 0xffu)) * 1099511628211ull;
            const int axis = static_cast<int>((i - source_vert_begin) % 3);
            src.bmin[axis] = std::min(src.bmin[axis], verts[i]);
            src.bmax[axis] = std::max(src.bmax[axis], verts[i]);
        }
        src.hash = h;
        sources.push_back(src);
    }
};

// Revolves a (radius, y) profile around local Y (spheres, capsules, cylinders).
void lathe(Geometry& g, const math::Mat4& m, math::Vec3 offset, const std::vector<math::Vec2>& profile, int segments) {
    const math::Vec3 center = m.transform_point(offset);
    auto point = [&](math::Vec2 p, int s) {
        const float a = 2.0f * kPi * static_cast<float>(s) / static_cast<float>(segments);
        return m.transform_point(offset + math::Vec3{p.x * std::cos(a), p.y, p.x * std::sin(a)});
    };
    for (std::size_t i = 0; i + 1 < profile.size(); ++i) {
        for (int s = 0; s < segments; ++s) {
            const math::Vec3 a = point(profile[i], s), b = point(profile[i], s + 1);
            const math::Vec3 c = point(profile[i + 1], s + 1), d = point(profile[i + 1], s);
            if (profile[i].x > 1e-6f) g.triangle(a, b, c, center);
            if (profile[i + 1].x > 1e-6f) g.triangle(a, c, d, center);
        }
    }
}

// Convex and mesh colliders contribute their source triangles with the authored winding (glTF:
// counter-clockwise front faces, so floors face up); a mirroring transform flips them back.
void add_mesh(Geometry& g, const math::Mat4& m, math::Vec3 offset, const physics::CollisionMesh& mesh) {
    const math::Vec3 x = (m * math::Vec4(1, 0, 0, 0)).xyz(), y = (m * math::Vec4(0, 1, 0, 0)).xyz(), z = (m * math::Vec4(0, 0, 1, 0)).xyz();
    const bool mirrored = math::dot(math::cross(x, y), z) < 0;
    const int first = static_cast<int>(g.verts.size() / 3);
    for (const math::Vec3& p : mesh.positions) (void)g.vertex(m.transform_point(p + offset));
    for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
        const int a = first + static_cast<int>(mesh.indices[i]);
        int b = first + static_cast<int>(mesh.indices[i + 1]), c = first + static_cast<int>(mesh.indices[i + 2]);
        if (mirrored) std::swap(b, c);
        g.tris.insert(g.tris.end(), {a, b, c});
    }
}

void add_collider(Geometry& g, const math::Mat4& m, const physics::ColliderComponent& c, const physics::CollisionMesh* mesh) {
    using Shape = physics::ColliderComponent::Shape;
    switch (c.shape) {
    case Shape::Box: {
        const math::Vec3 h = c.size * 0.5f;
        math::Vec3 p[8];
        for (int i = 0; i < 8; ++i)
            p[i] = m.transform_point(c.offset + math::Vec3{(i & 1) ? h.x : -h.x, (i & 2) ? h.y : -h.y, (i & 4) ? h.z : -h.z});
        const math::Vec3 center = m.transform_point(c.offset);
        static constexpr int kFaces[6][4] = {{0, 1, 3, 2}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 3, 7, 5}};
        for (const auto& f : kFaces) {
            g.triangle(p[f[0]], p[f[1]], p[f[2]], center);
            g.triangle(p[f[0]], p[f[2]], p[f[3]], center);
        }
        break;
    }
    case Shape::Sphere: {
        std::vector<math::Vec2> profile;
        for (int i = 0; i <= 8; ++i) {
            const float a = -kPi * 0.5f + kPi * static_cast<float>(i) / 8.0f;
            profile.push_back({c.radius * std::cos(a), c.radius * std::sin(a)});
        }
        lathe(g, m, c.offset, profile, 16);
        break;
    }
    case Shape::Capsule: {
        const float half = std::max(0.0f, c.height * 0.5f - c.radius);
        std::vector<math::Vec2> profile;
        for (int i = 0; i <= 4; ++i) {
            const float a = -kPi * 0.5f + kPi * 0.5f * static_cast<float>(i) / 4.0f;
            profile.push_back({c.radius * std::cos(a), -half + c.radius * std::sin(a)});
        }
        for (int i = 0; i <= 4; ++i) {
            const float a = kPi * 0.5f * static_cast<float>(i) / 4.0f;
            profile.push_back({c.radius * std::cos(a), half + c.radius * std::sin(a)});
        }
        lathe(g, m, c.offset, profile, 16);
        break;
    }
    case Shape::Cylinder: {
        const float h = c.height * 0.5f;
        lathe(g, m, c.offset, {{0, -h}, {c.radius, -h}, {c.radius, h}, {0, h}}, 16);
        break;
    }
    case Shape::Convex:
    case Shape::Mesh:
        if (mesh) add_mesh(g, m, c.offset, *mesh);
        break;
    }
}

[[nodiscard]] bool uses_mesh(const physics::ColliderComponent& c) {
    return c.shape == physics::ColliderComponent::Shape::Convex || c.shape == physics::ColliderComponent::Shape::Mesh;
}

// The first surface built for agent type `type` ("" = the default navmesh, ADR-2699).
const NavMeshSurfaceComponent* surface_of(Scene& scene, std::string_view type) {
    const NavMeshSurfaceComponent* found = nullptr;
    scene.world().each<NavMeshSurfaceComponent>([&](Entity, NavMeshSurfaceComponent& s) {
        if (!found && s.agent_type == type) found = &s;
    });
    return found;
}

// Visits every collider that contributes navmesh geometry: static ones as their shape, kinematic
// ones (moving platforms, spinning obstacles) as an upright bounding cylinder so rotating about Y
// does not change the navmesh. Dynamic bodies, triggers and agents are ignored. Convex/mesh
// colliders get their geometry from the bound physics world's mesh cache; without a world (or
// geometry) they are skipped.
template <typename Fn>
void each_static_collider(Scene& scene, std::uint32_t layer_mask, Fn&& fn) {
    ecs::World& w = scene.world();
    physics::PhysicsWorld* pw = physics::world_of(scene);
    w.each<physics::ColliderComponent>([&](Entity e, physics::ColliderComponent& c) {
        if (c.is_trigger) return;
        if (c.layer < 32 && !(layer_mask & (1u << c.layer))) return;
        bool kinematic = false;
        if (const auto* rb = w.get<physics::RigidBodyComponent>(e)) {
            if (rb->type == physics::BodyType::Dynamic) return;
            kinematic = rb->type == physics::BodyType::Kinematic;
        }
        if (w.has<NavAgentComponent>(e) || w.has<physics::CharacterControllerComponent>(e)) return;
        std::shared_ptr<const physics::CollisionMesh> mesh;
        if (uses_mesh(c)) {
            mesh = pw ? pw->mesh_cache().resolve(scene, e, c) : nullptr;
            if (!mesh || !mesh->bounds.valid()) return;
        }
        fn(e, c, kinematic, mesh.get());
    });
}

// Static height fields (terrains) placed by the translation and rotation of their world
// transform, like the physics body.
math::Mat4 rigid(const math::Mat4& world) {
    math::Vec3 t, sc;
    math::Quat q;
    math::decompose(world, t, q, sc);
    return math::Mat4::trs(t, q, {1, 1, 1});
}

// Large fields are sampled with a stride so at most kMaxFieldQuads quads per side reach Recast
// (its voxel resolution is coarser than that anyway).
constexpr std::uint32_t kMaxFieldQuads = 512;

template <typename Fn>
void each_static_heightfield(Scene& scene, std::uint32_t layer_mask, Fn&& fn) {
    scene.world().each<physics::StaticHeightfieldComponent>([&](Entity e, physics::StaticHeightfieldComponent& c) {
        if (c.resolution < 2 || !c.heights || c.heights->size() < static_cast<std::size_t>(c.resolution) * c.resolution) return;
        if (c.layer < 32 && !(layer_mask & (1u << c.layer))) return;
        fn(e, c);
    });
}

void add_heightfield(Geometry& g, const math::Mat4& m, const physics::StaticHeightfieldComponent& c) {
    const std::uint32_t quads = c.resolution - 1;
    const std::uint32_t stride = std::max(1u, (quads + kMaxFieldQuads - 1) / kMaxFieldQuads);
    std::vector<std::uint32_t> xs;
    for (std::uint32_t i = 0; i < quads; i += stride) xs.push_back(i);
    xs.push_back(quads);
    const auto& h = *c.heights;
    const math::Vec3 up = (m * math::Vec4(0, 1, 0, 0)).xyz();
    // Holes (ADR-0411): a vertex on a hole sample keeps a finite position (the offset height)
    // and every triangle touching it is left out, as in the collider.
    const auto hole = [&](std::uint32_t x, std::uint32_t z) { return h[static_cast<std::size_t>(z) * c.resolution + x] == physics::kHeightfieldHole; };
    auto point = [&](std::uint32_t x, std::uint32_t z) {
        const float y = hole(x, z) ? 0.0f : h[static_cast<std::size_t>(z) * c.resolution + x];
        return m.transform_point(c.offset + math::Vec3{static_cast<float>(x) * c.spacing.x, y, static_cast<float>(z) * c.spacing.y});
    };
    // With a stride, a coarse cell is cut when any sample inside it is a hole.
    const auto cell_hole = [&](std::size_t i, std::size_t j) {
        for (std::uint32_t z = xs[j]; z <= xs[j + 1]; ++z)
            for (std::uint32_t x = xs[i]; x <= xs[i + 1]; ++x)
                if (hole(x, z)) return true;
        return false;
    };
    bool any_hole = false;
    for (const float v : h)
        if (v == physics::kHeightfieldHole) {
            any_hole = true;
            break;
        }
    const std::size_t first = g.verts.size() / 3;
    const std::size_t n = xs.size();
    for (const std::uint32_t z : xs)
        for (const std::uint32_t x : xs) (void)g.vertex(point(x, z));
    for (std::size_t j = 0; j + 1 < n; ++j) {
        for (std::size_t i = 0; i + 1 < n; ++i) {
            const int a = static_cast<int>(first + j * n + i), b = a + 1;
            const int cc = static_cast<int>(first + (j + 1) * n + i), d = cc + 1;
            // Wind each triangle so its normal points along the field's up axis.
            auto tri = [&](int i0, int i1, int i2) {
                const auto v = [&](int k) { return vec_at(g.verts, k); };
                if (math::dot(math::cross(v(i1) - v(i0), v(i2) - v(i0)), up) < 0) std::swap(i1, i2);
                g.tris.insert(g.tris.end(), {i0, i1, i2});
            };
            if (any_hole && cell_hole(i, j)) continue;
            tri(a, cc, b);
            tri(b, cc, d);
        }
    }
}

struct Bound {
    math::Vec3 center; // on the vertical axis
    float radius{0}, y_min{0}, y_max{0};
};

// Rotation-about-Y invariant bound of a collider: vertical cylinder around the shape's center.
Bound upright_bound(const math::Mat4& m, const physics::ColliderComponent& c, const physics::CollisionMesh* mesh) {
    using Shape = physics::ColliderComponent::Shape;
    math::Vec3 h = c.shape == Shape::Box      ? c.size * 0.5f
                   : c.shape == Shape::Sphere ? math::Vec3{c.radius, c.radius, c.radius}
                                              : math::Vec3{c.radius, std::max(c.height * 0.5f, c.radius), c.radius};
    math::Vec3 centre = c.offset;
    if (mesh && uses_mesh(c)) {
        h = mesh->bounds.extents();
        centre = c.offset + mesh->bounds.center();
    }
    Bound b;
    b.center = m.transform_point(centre);
    b.y_min = FLT_MAX, b.y_max = -FLT_MAX;
    for (int i = 0; i < 8; ++i) {
        const math::Vec3 p = m.transform_point(centre + math::Vec3{(i & 1) ? h.x : -h.x, (i & 2) ? h.y : -h.y, (i & 4) ? h.z : -h.z});
        b.radius = std::max(b.radius, std::hypot(p.x - b.center.x, p.z - b.center.z));
        b.y_min = std::min(b.y_min, p.y), b.y_max = std::max(b.y_max, p.y);
    }
    // Quantize (2 cm) so tiny numeric drift from a spinning transform does not trigger rebuilds.
    auto q = [](float v) { return std::round(v * 50.0f) / 50.0f; };
    b.center = {q(b.center.x), q(b.center.y), q(b.center.z)};
    b.radius = q(b.radius + 0.01f), b.y_min = q(b.y_min), b.y_max = q(b.y_max);
    return b;
}

void add_bound(Geometry& g, const Bound& b) {
    const math::Mat4 m = math::Mat4::trs({b.center.x, 0, b.center.z}, {}, {1, 1, 1});
    lathe(g, m, {}, {{0, b.y_min}, {b.radius, b.y_min}, {b.radius, b.y_max}, {0, b.y_max}}, 16);
}

struct Hasher {
    std::uint64_t h{1469598103934665603ull};
    void bytes(const void* p, std::size_t n) {
        const auto* b = static_cast<const unsigned char*>(p);
        for (std::size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    }
    template <typename T>
    void value(const T& v) {
        bytes(&v, sizeof(T));
    }
};

// Hashes where a static collider's surface is. Spheres, capsules and cylinders look the same
// after any turn about their own axis (a sentry base sweeping, a spinning column), so for them
// only the world centre, the world axis and the scaled extents count, quantised to 1 mm;
// otherwise a script turning one in place would rebuild the whole navmesh every few frames.
void hash_placement(Hasher& hs, const math::Mat4& m, const physics::ColliderComponent& c, const physics::CollisionMesh* mesh) {
    using Shape = physics::ColliderComponent::Shape;
    const bool round = !(mesh && uses_mesh(c)) && (c.shape == Shape::Sphere || c.shape == Shape::Capsule || c.shape == Shape::Cylinder);
    const math::Vec3 x = m.transform_vector({1, 0, 0}), y = m.transform_vector({0, 1, 0}), z = m.transform_vector({0, 0, 1});
    const float lx = math::length(x), ly = math::length(y), lz = math::length(z);
    // A cross-section squashed by non-uniform scale is an ellipse, and turning it does matter.
    const bool even = std::abs(lx - lz) <= 1e-4f * std::max(lx, lz) && (c.shape != Shape::Sphere || std::abs(lx - ly) <= 1e-4f * std::max(lx, ly));
    if (!round || !even) {
        hs.bytes(&m, sizeof(m));
        return;
    }
    auto q = [](float v) { return static_cast<std::int32_t>(std::lround(v * 1000.0f)); };
    const math::Vec3 centre = m.transform_point(c.offset);
    const std::int32_t key[] = {q(centre.x), q(centre.y), q(centre.z), q(lx), q(ly), q(lz),
                                c.shape == Shape::Sphere ? 0 : q(y.x / std::max(ly, 1e-6f)),
                                c.shape == Shape::Sphere ? 0 : q(y.y / std::max(ly, 1e-6f)),
                                c.shape == Shape::Sphere ? 0 : q(y.z / std::max(ly, 1e-6f))};
    hs.bytes(key, sizeof(key));
}

std::uint64_t geometry_signature(Scene& scene, const NavMeshSurfaceComponent& s) {
    Hasher hs;
    hs.value(s.agent_radius), hs.value(s.agent_height), hs.value(s.max_climb), hs.value(s.max_slope);
    hs.value(s.cell_size), hs.value(s.cell_height), hs.value(s.layer_mask);
    each_static_collider(scene, s.layer_mask,
                         [&](Entity e, const physics::ColliderComponent& c, bool kinematic, const physics::CollisionMesh* mesh) {
        hs.value(e.bits());
        hs.value(kinematic);
        const math::Mat4 m = scene.world_matrix(e);
        if (kinematic) {
            const Bound b = upright_bound(m, c, mesh);
            hs.value(b.center), hs.value(b.radius), hs.value(b.y_min), hs.value(b.y_max);
            return;
        }
        hs.value(c.shape), hs.value(c.size), hs.value(c.radius), hs.value(c.height), hs.value(c.offset);
        hs.value(mesh); // cached geometry: a reloaded mesh is a new object
        hash_placement(hs, m, c, mesh);
    });
    scene.world().each<NavLinkComponent>([&](Entity e, NavLinkComponent& l) {
        hs.value(e.bits());
        hs.value(l.start), hs.value(l.end), hs.value(l.radius), hs.value(l.bidirectional), hs.value(l.enabled), hs.value(l.cost);
        const math::Mat4 m = scene.world_matrix(e);
        hs.bytes(&m, sizeof(m));
    });
    scene.world().each<NavObstacleComponent>([&](Entity e, NavObstacleComponent& o) {
        if (!o.enabled) return;
        hs.value(e.bits());
        hs.value(o.size), hs.value(o.offset);
        const math::Mat4 m = scene.world_matrix(e);
        hs.bytes(&m, sizeof(m));
    });
    scene.world().each<NavAreaComponent>([&](Entity e, NavAreaComponent& a) {
        if (!a.enabled) return;
        hs.value(e.bits());
        hs.value(a.size), hs.value(a.offset), hs.value(a.cost), hs.value(a.walkable);
        const math::Mat4 m = scene.world_matrix(e);
        hs.bytes(&m, sizeof(m));
    });
    each_static_heightfield(scene, s.layer_mask, [&](Entity e, const physics::StaticHeightfieldComponent& c) {
        hs.value(e.bits());
        // height_revision: in-place edits (run-time sculpting, holes) re-cook the touched tiles.
        hs.value(c.resolution), hs.value(c.revision), hs.value(c.height_revision), hs.value(c.offset), hs.value(c.spacing);
        hs.value(c.heights.get());
        const math::Mat4 m = rigid(scene.world_matrix(e));
        hs.bytes(&m, sizeof(m));
    });
    return hs.h;
}

math::Vec3 vec(const float* p) { return {p[0], p[1], p[2]}; }

float shortest_angle(float from, float to) {
    float d = std::fmod(to - from, 2.0f * kPi);
    if (d > kPi) d -= 2.0f * kPi;
    if (d < -kPi) d += 2.0f * kPi;
    return d;
}

std::mt19937* g_random = nullptr;
float random_unit() { return std::uniform_real_distribution<float>(0.0f, 0.99999f)(*g_random); }

// Convex hull (counter-clockwise, Andrew's monotone chain) of XZ points.
std::vector<math::Vec2> hull_xz(std::vector<math::Vec2> pts) {
    std::sort(pts.begin(), pts.end(), [](math::Vec2 a, math::Vec2 b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
    pts.erase(std::unique(pts.begin(), pts.end(), [](math::Vec2 a, math::Vec2 b) { return a.x == b.x && a.y == b.y; }), pts.end());
    if (pts.size() < 3) return {};
    const auto cross = [](math::Vec2 o, math::Vec2 a, math::Vec2 b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); };
    std::vector<math::Vec2> h(pts.size() * 2);
    std::size_t k = 0;
    for (const math::Vec2 p : pts) {
        while (k >= 2 && cross(h[k - 2], h[k - 1], p) <= 0) --k;
        h[k++] = p;
    }
    for (std::size_t i = pts.size() - 1, t = k + 1; i-- > 0;) {
        while (k >= t && cross(h[k - 2], h[k - 1], pts[i]) <= 0) --k;
        h[k++] = pts[i];
    }
    h.resize(k - 1);
    return h;
}

// Gathers the scene's enabled NavArea volumes into `geo` (ADR-1229). Walkable volumes with a cost
// above 1 get one Detour area id per distinct cost (ids 1 to 62, cheapest first; more than 62
// distinct costs share ids, each group taking its highest cost); unwalkable ones mark
// RC_NULL_AREA. Volumes are marked cheapest first and unwalkable last, so where they overlap the
// higher cost wins and a cut-out wins over every cost. NavLinks with a cost above 1 (ADR-1236)
// take ids from the same numbering.
void gather_areas(Scene& scene, Geometry& geo) {
    struct Raw {
        Geometry::Area area;
        float cost{1};
        bool walkable{true};
    };
    std::vector<Raw> raw;
    scene.world().each<NavAreaComponent>([&](Entity e, NavAreaComponent& c) {
        if (!c.enabled) return;
        const math::Mat4 m = scene.world_matrix(e);
        const math::Vec3 h{std::fabs(c.size.x) * 0.5f, std::fabs(c.size.y) * 0.5f, std::fabs(c.size.z) * 0.5f};
        std::vector<math::Vec2> foot;
        Raw r;
        r.area.hmin = FLT_MAX, r.area.hmax = -FLT_MAX;
        for (int i = 0; i < 8; ++i) {
            const math::Vec3 p = m.transform_point(c.offset + math::Vec3{(i & 1) ? h.x : -h.x, (i & 2) ? h.y : -h.y, (i & 4) ? h.z : -h.z});
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return;
            foot.push_back({p.x, p.z});
            r.area.hmin = std::min(r.area.hmin, p.y), r.area.hmax = std::max(r.area.hmax, p.y);
        }
        const std::vector<math::Vec2> outline = hull_xz(std::move(foot));
        if (outline.empty() || r.area.hmax <= r.area.hmin) return;
        r.area.bmin[0] = r.area.bmin[1] = FLT_MAX;
        r.area.bmax[0] = r.area.bmax[1] = -FLT_MAX;
        for (const math::Vec2 q : outline) {
            r.area.verts.insert(r.area.verts.end(), {q.x, 0.0f, q.y});
            r.area.bmin[0] = std::min(r.area.bmin[0], q.x), r.area.bmax[0] = std::max(r.area.bmax[0], q.x);
            r.area.bmin[1] = std::min(r.area.bmin[1], q.y), r.area.bmax[1] = std::max(r.area.bmax[1], q.y);
        }
        r.walkable = c.walkable;
        r.cost = std::isfinite(c.cost) ? std::max(c.cost, 1.0f) : 1.0f;
        if (r.walkable && r.cost <= 1.0f) return; // plain ground: nothing to mark
        raw.push_back(std::move(r));
    });
    std::vector<float> costs;
    for (const Raw& r : raw)
        if (r.walkable) costs.push_back(r.cost);
    for (const Geometry::Link& l : geo.links) // NavLink costs share the area ids (ADR-1236)
        if (l.cost > 1.0f) costs.push_back(l.cost);
    std::sort(costs.begin(), costs.end());
    costs.erase(std::unique(costs.begin(), costs.end()), costs.end());
    constexpr std::size_t kIds = 62;
    const auto id_of = [&](float cost) {
        const auto rank = static_cast<std::size_t>(std::lower_bound(costs.begin(), costs.end(), cost) - costs.begin());
        return static_cast<unsigned char>(1 + (costs.size() <= kIds ? rank : rank * kIds / costs.size()));
    };
    for (const float c : costs) {
        float& slot = geo.area_costs[id_of(c)];
        slot = std::max(slot == 1.0f ? c : slot, c);
    }
    std::stable_sort(raw.begin(), raw.end(), [](const Raw& a, const Raw& b) {
        if (a.walkable != b.walkable) return a.walkable;
        return a.cost < b.cost;
    });
    for (Raw& r : raw) {
        r.area.id = r.walkable ? id_of(r.cost) : static_cast<unsigned char>(RC_NULL_AREA);
        Hasher ha;
        ha.value(r.area.id), ha.value(r.area.hmin), ha.value(r.area.hmax);
        ha.value(geo.area_costs[r.area.id]);
        ha.bytes(r.area.verts.data(), r.area.verts.size() * sizeof(float));
        r.area.hash = ha.h;
        geo.areas.push_back(std::move(r.area));
    }
    for (Geometry::Link& l : geo.links) {
        if (l.cost <= 1.0f) continue;
        l.area = id_of(l.cost);
        Hasher hl;
        hl.value(l.hash), hl.value(l.area), hl.value(geo.area_costs[l.area]);
        l.hash = hl.h;
    }
}

// Gathers the enabled NavObstacle boxes (ADR-2604): the outline of each footprint seen from above,
// grown by the agent radius (the heightfield is already eroded when they are marked) and reaching
// max_climb below the box, so the floor it stands on is cut.
void gather_obstacles(Scene& scene, const NavMeshSurfaceComponent& s, Geometry& geo) {
    const float grow = std::isfinite(s.agent_radius) ? std::max(s.agent_radius, 0.0f) : 0.0f;
    const float below = std::isfinite(s.max_climb) ? std::max(s.max_climb, 0.0f) : 0.0f;
    scene.world().each<NavObstacleComponent>([&](Entity e, NavObstacleComponent& c) {
        if (!c.enabled) return;
        const math::Mat4 m = scene.world_matrix(e);
        const math::Vec3 h{std::fabs(c.size.x) * 0.5f, std::fabs(c.size.y) * 0.5f, std::fabs(c.size.z) * 0.5f};
        std::vector<math::Vec2> foot;
        Geometry::Area a;
        a.id = RC_NULL_AREA;
        a.hmin = FLT_MAX, a.hmax = -FLT_MAX;
        for (int i = 0; i < 8; ++i) {
            const math::Vec3 p = m.transform_point(c.offset + math::Vec3{(i & 1) ? h.x : -h.x, (i & 2) ? h.y : -h.y, (i & 4) ? h.z : -h.z});
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return;
            foot.push_back({p.x, p.z});
            a.hmin = std::min(a.hmin, p.y), a.hmax = std::max(a.hmax, p.y);
        }
        const std::vector<math::Vec2> outline = hull_xz(std::move(foot));
        if (outline.empty() || a.hmax <= a.hmin) return;
        a.hmin -= below;
        std::vector<float> hull;
        for (const math::Vec2 q : outline) hull.insert(hull.end(), {q.x, 0.0f, q.y});
        const int n = static_cast<int>(outline.size());
        if (grow > 0.0f) {
            std::vector<float> grown(static_cast<std::size_t>(n) * 2 * 3 * 4);
            const int out = rcOffsetPoly(hull.data(), n, grow, grown.data(), static_cast<int>(grown.size() / 3));
            if (out >= 3) {
                grown.resize(static_cast<std::size_t>(out) * 3);
                hull = std::move(grown);
            }
        }
        a.bmin[0] = a.bmin[1] = FLT_MAX;
        a.bmax[0] = a.bmax[1] = -FLT_MAX;
        for (std::size_t k = 0; k + 2 < hull.size(); k += 3) {
            a.bmin[0] = std::min(a.bmin[0], hull[k]), a.bmax[0] = std::max(a.bmax[0], hull[k]);
            a.bmin[1] = std::min(a.bmin[1], hull[k + 2]), a.bmax[1] = std::max(a.bmax[1], hull[k + 2]);
        }
        a.verts = std::move(hull);
        Hasher ha;
        ha.value(a.hmin), ha.value(a.hmax);
        ha.bytes(a.verts.data(), a.verts.size() * sizeof(float));
        a.hash = ha.h ^ 0x0b57ac1eull;
        geo.obstacles.push_back(std::move(a));
    });
}

// Marks the NavArea volumes overlapping the compact heightfield (after erosion, before regions, as
// the Recast sample does, so region and polygon borders follow the volumes).
void mark_areas(rcContext& ctx, const Geometry& geo, rcCompactHeightfield& chf) {
    for (const auto* list : {&geo.areas, &geo.obstacles}) // obstacles last: a hole wins over every cost
        for (const Geometry::Area& a : *list) {
            if (a.bmax[0] < chf.bmin[0] || a.bmin[0] > chf.bmax[0] || a.bmax[1] < chf.bmin[2] || a.bmin[1] > chf.bmax[2]) continue;
            rcMarkConvexPolyArea(&ctx, a.verts.data(), static_cast<int>(a.verts.size() / 3), a.hmin, a.hmax, a.id, chf);
        }
}

// Heightfields kept for carving (ADR-2604): the eroded compact heightfield of a tile, before any
// area marking, with the hash of the geometry it was voxelised from.
struct CachedTile {
    std::shared_ptr<const rcCompactHeightfield> chf;
    std::uint64_t geo_hash{0};
    std::uint64_t bytes{0};
};

std::uint64_t chf_bytes(const rcCompactHeightfield& c) {
    return static_cast<std::uint64_t>(c.width) * static_cast<std::uint64_t>(c.height) * sizeof(rcCompactCell) +
           static_cast<std::uint64_t>(c.spanCount) * (sizeof(rcCompactSpan) + 1);
}

// Deep copy of a compact heightfield before its distance field and regions are built (Recast has
// no copy). Null when an allocation fails.
rcCompactHeightfield* copy_chf(const rcCompactHeightfield& src) {
    rcCompactHeightfield* c = rcAllocCompactHeightfield();
    if (!c) return nullptr;
    c->width = src.width, c->height = src.height, c->spanCount = src.spanCount;
    c->walkableHeight = src.walkableHeight, c->walkableClimb = src.walkableClimb, c->borderSize = src.borderSize;
    c->maxDistance = 0, c->maxRegions = 0;
    rcVcopy(c->bmin, src.bmin), rcVcopy(c->bmax, src.bmax);
    c->cs = src.cs, c->ch = src.ch;
    const auto ncells = static_cast<std::size_t>(src.width) * static_cast<std::size_t>(src.height);
    const auto nspans = static_cast<std::size_t>(src.spanCount);
    c->cells = static_cast<rcCompactCell*>(rcAlloc(sizeof(rcCompactCell) * std::max<std::size_t>(ncells, 1), RC_ALLOC_PERM));
    c->spans = static_cast<rcCompactSpan*>(rcAlloc(sizeof(rcCompactSpan) * std::max<std::size_t>(nspans, 1), RC_ALLOC_PERM));
    c->areas = static_cast<unsigned char*>(rcAlloc(std::max<std::size_t>(nspans, 1), RC_ALLOC_PERM));
    if (!c->cells || !c->spans || !c->areas) {
        rcFreeCompactHeightfield(c);
        return nullptr;
    }
    if (ncells) std::memcpy(c->cells, src.cells, sizeof(rcCompactCell) * ncells);
    if (nspans) {
        std::memcpy(c->spans, src.spans, sizeof(rcCompactSpan) * nspans);
        std::memcpy(c->areas, src.areas, nspans);
    }
    return c;
}

// Voxel columns above which the automatic mode switches to a tiled navmesh.
constexpr double kAutoTileCells = 1024.0 * 1024.0;
constexpr int kAutoTileCellsPerSide = 256;
// Agent sizes in voxels are saturated here before Recast sees them: an absurd agent size from a
// settings file used to overflow the float-to-int conversion (ADR-1332). Recast spans are at most
// 8191 voxels tall, so the limit never changes a real bake.
constexpr int kMaxAgentCells = 1 << 16;
constexpr int kMaxTiles = 4096; // 12 tile bits; 10+ poly bits keep 32-bit poly refs valid

[[nodiscard]] bool wants_tiles(const Geometry& geo, const NavMeshSurfaceComponent& s) {
    if (geo.tris.empty()) return false;
    if (s.tile_size > 0.0f || !geo.obstacles.empty()) return true; // carving works per tile (ADR-2604)
    const double cs = std::max(s.cell_size, 0.01f);
    return (geo.bmax[0] - geo.bmin[0]) / cs * ((geo.bmax[2] - geo.bmin[2]) / cs) > kAutoTileCells;
}

rcConfig make_grid_config(const Geometry& geo, const NavMeshSurfaceComponent& s, bool tiled = false) {
    rcConfig cfg{};
    cfg.cs = std::max(s.cell_size, 0.01f);
    cfg.ch = std::max(s.cell_height, 0.01f);
    // Keep the voxel grid bounded on very large single-tile levels; tiled meshes keep full detail
    // (the tile layout bounds the work per tile instead).
    const float extent_x = geo.bmax[0] - geo.bmin[0], extent_z = geo.bmax[2] - geo.bmin[2];
    const float max_cells = tiled ? 65536.0f * 65536.0f : 4096.0f * 4096.0f;
    if (extent_x / cfg.cs * (extent_z / cfg.cs) > max_cells) cfg.cs = std::sqrt(extent_x * extent_z / max_cells);
    cfg.walkableSlopeAngle = std::clamp(s.max_slope, 0.0f, 89.0f);
    cfg.walkableHeight = math::ceil_to_int(std::max(s.agent_height, cfg.ch) / cfg.ch, 1, kMaxAgentCells);
    cfg.walkableClimb = math::floor_to_int(std::max(s.max_climb, 0.0f) / cfg.ch, 0, kMaxAgentCells);
    cfg.walkableRadius = math::ceil_to_int(std::max(s.agent_radius, 0.0f) / cfg.cs, 0, kMaxAgentCells);
    cfg.maxEdgeLen = static_cast<int>(12.0f / cfg.cs);
    cfg.maxSimplificationError = 1.3f;
    cfg.minRegionArea = 8 * 8;
    cfg.mergeRegionArea = 20 * 20;
    cfg.maxVertsPerPoly = 6;
    cfg.detailSampleDist = cfg.cs * 6.0f;
    cfg.detailSampleMaxError = cfg.ch * 1.0f;
    rcVcopy(cfg.bmin, geo.bmin);
    rcVcopy(cfg.bmax, geo.bmax);
    cfg.bmax[1] += s.agent_height; // headroom above the highest surface
    if (geo.tris.empty()) return cfg;
    rcCalcGridSize(cfg.bmin, cfg.bmax, cfg.cs, &cfg.width, &cfg.height);
    return cfg;
}

// Off-mesh connection arrays for dtCreateNavMeshData (Detour keeps those that start in the tile).
struct LinkParams {
    std::vector<float> verts, rads;
    std::vector<unsigned short> flags;
    std::vector<unsigned char> areas, dirs;
    std::vector<unsigned int> ids;
    explicit LinkParams(const Geometry& geo) {
        for (std::size_t i = 0; i < geo.links.size(); ++i) {
            const Geometry::Link& l = geo.links[i];
            verts.insert(verts.end(), {l.a[0], l.a[1], l.a[2], l.b[0], l.b[1], l.b[2]});
            rads.push_back(l.radius);
            flags.push_back(kWalkFlag);
            areas.push_back(l.area);
            dirs.push_back(l.bidirectional ? DT_OFFMESH_CON_BIDIR : 0);
            ids.push_back(static_cast<unsigned int>(i));
        }
    }
    void apply(dtNavMeshCreateParams& p) const {
        if (rads.empty()) return;
        p.offMeshConVerts = verts.data();
        p.offMeshConRad = rads.data();
        p.offMeshConFlags = flags.data();
        p.offMeshConAreas = areas.data();
        p.offMeshConDir = dirs.data();
        p.offMeshConUserID = ids.data();
        p.offMeshConCount = static_cast<int>(rads.size());
    }
};

// Tile grid of a tiled navmesh. Two builds with equal layouts can swap individual tiles.
struct TileLayout {
    bool tiled{false};
    float orig[3]{0, 0, 0};
    float tile_world{0};  // tile side in metres
    int tile_cells{0};    // tile side in voxels
    int tw{0}, th{0};     // tiles along X and Z
    float cs{0};
    int border{0};        // voxels of overlap rasterized around each tile
    int max_polys{0};
    std::uint64_t settings_hash{0};
    [[nodiscard]] bool same_grid(const TileLayout& o) const noexcept {
        return tiled && o.tiled && orig[0] == o.orig[0] && orig[2] == o.orig[2] && tile_world == o.tile_world &&
               tile_cells == o.tile_cells && tw == o.tw && th == o.th && cs == o.cs && settings_hash == o.settings_hash;
    }
    [[nodiscard]] int count() const noexcept { return tw * th; }
};

std::uint64_t surface_hash(const NavMeshSurfaceComponent& s) {
    Hasher hs;
    hs.value(s.agent_radius), hs.value(s.agent_height), hs.value(s.max_climb), hs.value(s.max_slope);
    hs.value(s.cell_size), hs.value(s.cell_height), hs.value(s.tile_size);
    return hs.h;
}

TileLayout make_tile_layout(const Geometry& geo, const NavMeshSurfaceComponent& s, const rcConfig& cfg) {
    TileLayout L;
    L.tiled = true;
    L.cs = cfg.cs;
    L.border = cfg.walkableRadius + 3;
    L.settings_hash = surface_hash(s);
    int cells = s.tile_size > 0.0f ? math::ceil_to_int(s.tile_size / cfg.cs, 32, 1024) : kAutoTileCellsPerSide;
    cells = std::clamp(cells, 32, 1024);
    for (;;) {
        L.tile_cells = cells;
        L.tile_world = static_cast<float>(cells) * cfg.cs;
        // Snap the origin to the tile grid so geometry growing at one edge keeps the other tiles.
        L.orig[0] = std::floor(geo.bmin[0] / L.tile_world) * L.tile_world;
        L.orig[1] = cfg.bmin[1];
        L.orig[2] = std::floor(geo.bmin[2] / L.tile_world) * L.tile_world;
        L.tw = math::ceil_to_int((geo.bmax[0] - L.orig[0]) / L.tile_world, 1, std::numeric_limits<int>::max());
        L.th = math::ceil_to_int((geo.bmax[2] - L.orig[2]) / L.tile_world, 1, std::numeric_limits<int>::max());
        if (L.count() <= kMaxTiles || cells >= 4096) break;
        cells *= 2;
    }
    const int tile_bits = static_cast<int>(dtIlog2(dtNextPow2(static_cast<unsigned>(std::max(L.count(), 1)))));
    L.max_polys = 1 << std::min(22 - tile_bits, 16);
    return L;
}

// Tile (x, z) bounds in world XZ including the rasterization border.
void tile_bounds(const TileLayout& L, int tx, int tz, float bmin[2], float bmax[2]) {
    const float pad = static_cast<float>(L.border) * L.cs;
    bmin[0] = L.orig[0] + static_cast<float>(tx) * L.tile_world - pad;
    bmin[1] = L.orig[2] + static_cast<float>(tz) * L.tile_world - pad;
    bmax[0] = L.orig[0] + static_cast<float>(tx + 1) * L.tile_world + pad;
    bmax[1] = L.orig[2] + static_cast<float>(tz + 1) * L.tile_world + pad;
}

// Inclusive tile index range touched by an XZ box (with the border), clamped to the grid.
void tile_range(const TileLayout& L, float minx, float minz, float maxx, float maxz, int& x0, int& z0, int& x1, int& z1) {
    const float pad = static_cast<float>(L.border) * L.cs;
    x0 = math::floor_to_int((minx - pad - L.orig[0]) / L.tile_world, 0, L.tw - 1);
    z0 = math::floor_to_int((minz - pad - L.orig[2]) / L.tile_world, 0, L.th - 1);
    x1 = math::floor_to_int((maxx + pad - L.orig[0]) / L.tile_world, 0, L.tw - 1);
    z1 = math::floor_to_int((maxz + pad - L.orig[2]) / L.tile_world, 0, L.th - 1);
}

// Per-tile content hashes. `geo_hashes`, when given, receives the part that decides the voxelised
// heightfield (settings and source geometry); areas, obstacles and links only change later stages,
// so a tile whose geometry hash is unchanged can be re-cooked from its cached heightfield (ADR-2604).
// `obstacle_tiles`, when given, flags the tiles a NavObstacle touches.
std::vector<std::uint64_t> tile_hashes(const Geometry& geo, const TileLayout& L, std::vector<std::uint64_t>* geo_hashes = nullptr,
                                       std::vector<std::uint8_t>* obstacle_tiles = nullptr) {
    std::vector<std::uint64_t> h(static_cast<std::size_t>(L.count()), L.settings_hash);
    for (const Geometry::Source& src : geo.sources) {
        int x0, z0, x1, z1;
        tile_range(L, src.bmin[0], src.bmin[2], src.bmax[0], src.bmax[2], x0, z0, x1, z1);
        for (int z = z0; z <= z1; ++z)
            for (int x = x0; x <= x1; ++x) {
                std::uint64_t& t = h[static_cast<std::size_t>(z) * static_cast<std::size_t>(L.tw) + static_cast<std::size_t>(x)];
                t = (t ^ src.hash) * 1099511628211ull + 0x9e3779b97f4a7c15ull;
            }
    }
    if (geo_hashes) *geo_hashes = h;
    if (obstacle_tiles) obstacle_tiles->assign(h.size(), 0);
    for (const auto* list : {&geo.areas, &geo.obstacles})
        for (const Geometry::Area& a : *list) {
            int x0, z0, x1, z1;
            tile_range(L, a.bmin[0], a.bmin[1], a.bmax[0], a.bmax[1], x0, z0, x1, z1);
            for (int z = z0; z <= z1; ++z)
                for (int x = x0; x <= x1; ++x) {
                    const std::size_t i = static_cast<std::size_t>(z) * static_cast<std::size_t>(L.tw) + static_cast<std::size_t>(x);
                    h[i] = (h[i] ^ a.hash) * 1099511628211ull + 0x9e3779b97f4a7c15ull;
                    if (obstacle_tiles && list == &geo.obstacles) (*obstacle_tiles)[i] = 1;
                }
        }
    for (const Geometry::Link& l : geo.links) // a link lives in the tiles of its ends
        for (const float* p : {l.a, l.b}) {
            int x0, z0, x1, z1;
            tile_range(L, p[0] - l.radius, p[2] - l.radius, p[0] + l.radius, p[2] + l.radius, x0, z0, x1, z1);
            for (int z = z0; z <= z1; ++z)
                for (int x = x0; x <= x1; ++x) {
                    std::uint64_t& t = h[static_cast<std::size_t>(z) * static_cast<std::size_t>(L.tw) + static_cast<std::size_t>(x)];
                    t = (t ^ l.hash) * 1099511628211ull + 0x9e3779b97f4a7c15ull;
                }
        }
    return h;
}

// Tile cache key (ADR-2706): the tile's content hash, where it sits in which grid, and the area
// cost table (costs renumber Detour area ids, so a tile cooked under other costs means other costs).
std::uint64_t tile_cache_key(const TileLayout& L, int index, std::uint64_t content, const std::array<float, 64>& area_costs) {
    Hasher h;
    h.value(content), h.value(L.settings_hash), h.value(L.orig[0]), h.value(L.orig[2]), h.value(L.tile_world);
    h.value(L.tile_cells), h.value(L.max_polys), h.value(index % std::max(L.tw, 1)), h.value(index / std::max(L.tw, 1));
    h.bytes(area_costs.data(), sizeof(float) * area_costs.size());
    return h.h;
}

} // namespace

// ---- system ---------------------------------------------------------------------------------------

struct NavigationSystem::BuildJob {
    std::shared_ptr<Geometry> geo{std::make_shared<Geometry>()};
    NavMeshSurfaceComponent surface;
    std::chrono::steady_clock::time_point t0;
    TileLayout layout;                  // tiled builds
    std::vector<std::uint64_t> hashes;  // per tile
    std::vector<int> build;             // tile indices to cook (all, or the changed ones)
    bool incremental{false};
    unsigned threads{1};
    // Carving (ADR-2604): per-tile geometry hashes, the tiles under obstacles, and the cached
    // heightfields of the live mesh's grid (empty when the grid changed).
    std::vector<std::uint64_t> geo_hashes;
    std::vector<std::uint8_t> obstacle_tiles;
    std::vector<CachedTile> cache;
    // Tile cache (ADR-2706): per entry of `build`, its key and the cooked bytes when cached.
    std::vector<std::uint64_t> keys;
    std::vector<std::shared_ptr<const std::vector<unsigned char>>> reuse;
};

struct NavigationSystem::Cooked {
    unsigned char* data{nullptr}; // Detour tile data (nullptr: nothing walkable)
    int size{0};
    std::uint32_t polygons{0}, vertices{0}, source_triangles{0};
    std::string error;
    NavMeshSurfaceComponent surface;
    std::chrono::steady_clock::time_point t0;
    std::array<float, 64> area_costs{}; // per Detour area id (ADR-1229)
    struct Tile {
        int x{0}, z{0};
        unsigned char* data{nullptr}; // nullptr: the tile has nothing walkable (removes the old one)
        int size{0};
        bool carved{false}; // cooked from a cached heightfield (ADR-2604)
        bool reused{false}; // copied from the tile cache (ADR-2706)
        std::uint64_t key{0};
        std::shared_ptr<const rcCompactHeightfield> keep; // freshly voxelised heightfield to cache
    };
    TileLayout layout;
    std::vector<std::uint64_t> hashes;
    std::vector<std::uint64_t> geo_hashes;
    std::vector<std::uint8_t> obstacle_tiles;
    std::vector<Tile> tiles;
    bool incremental{false};
    Cooked() = default;
    Cooked(const Cooked&) = delete;
    Cooked& operator=(const Cooked&) = delete;
    ~Cooked() {
        if (data) dtFree(data);
        for (Tile& t : tiles)
            if (t.data) dtFree(t.data);
    }
};

struct NavigationSystem::Impl {
    struct Agent {
        int idx{-1};
        bool character{false};
        bool has_destination{false};
        bool reached{false};
        math::Vec3 destination;
        math::Vec3 written; // last position written to the entity (detects teleports)
        NavAgentComponent params;
        // Crossing a NavLink (ADR-1240): out of the crowd and moved along the link by the system.
        struct Crossing {
            Entity link;
            std::string tag;
            math::Vec3 init, from, to;
            float t{0}, duration{0}, arc{0};
            // Stand-in crowd slot (ADR-1464): placed at the crossing agent and given its velocity
            // each frame, with Detour's own movement off, so walking agents avoid it. -1 = none.
            int ghost{-1};
            math::Vec3 last;
        };
        std::optional<Crossing> crossing;
        // Link capacity (ADR-1457): queued for a full link (in the crowd, standing, no target), or
        // let through and holding a place on it until Detour starts the crossing.
        Entity waiting_link;
        std::uint64_t wait_seq{0};
        Entity reserved_link;
        float reserved_time{0};
    };
    std::uint64_t next_wait_seq{1};

    NavigationSettings settings;
    // Agent type (ADR-2699): "" for the default system, which owns one child system per other
    // type a NavMeshSurface names (sorted by type).
    std::string type;
    std::vector<std::unique_ptr<NavigationSystem>> subs;
    [[nodiscard]] NavigationSystem* sub(std::string_view t) const noexcept {
        for (const auto& n : subs) {
            if (n->impl_->type == t) return n.get();
        }
        return nullptr;
    }
    dtNavMesh* mesh{nullptr};
    dtNavMeshQuery* query{nullptr};
    dtCrowd* crowd{nullptr};
    dtQueryFilter filter;
    NavMeshSurfaceComponent surface;
    std::uint64_t signature{0};
    TileLayout layout;                  // of the live mesh when tiled
    std::vector<std::uint64_t> hashes;  // per tile of the live mesh
    std::array<float, 64> area_costs{}; // of the live mesh (ADR-1229)
    std::vector<CachedTile> carve_cache; // per tile of `layout` (ADR-2604); empty entries = none
    std::uint64_t carve_bytes{0};
    // Cooked tiles by content key (ADR-2706). Survives full rebuilds and grid changes: the key
    // holds the tile's grid position, so a tile only matches where it was cooked.
    struct CookedTile {
        std::shared_ptr<const std::vector<unsigned char>> bytes;
        std::uint64_t used{0};
    };
    std::unordered_map<std::uint64_t, CookedTile> tile_cache;
    std::uint64_t tile_cache_bytes{0}, tile_cache_tick{0};
    std::optional<math::Aabb> extent; // ADR-2706
    void cache_tile(std::uint64_t key, const unsigned char* data, int size) {
        if (!data || size <= 0 || static_cast<std::uint64_t>(size) > settings.tile_cache_bytes) return;
        auto [it, fresh] = tile_cache.try_emplace(key);
        if (!fresh) {
            it->second.used = ++tile_cache_tick;
            return;
        }
        it->second = {std::make_shared<const std::vector<unsigned char>>(data, data + size), ++tile_cache_tick};
        tile_cache_bytes += static_cast<std::uint64_t>(size);
        if (tile_cache_bytes <= settings.tile_cache_bytes) return;
        // Over budget: drop the least recently used quarter (at least enough to fit) in one pass.
        std::vector<std::pair<std::uint64_t, std::uint64_t>> by_use; // (used, key)
        by_use.reserve(tile_cache.size());
        for (const auto& [k, e] : tile_cache) by_use.emplace_back(e.used, k);
        std::sort(by_use.begin(), by_use.end());
        const std::uint64_t target = settings.tile_cache_bytes - settings.tile_cache_bytes / 4;
        for (const auto& [used, k] : by_use) {
            if (tile_cache_bytes <= target) break;
            auto e = tile_cache.find(k);
            tile_cache_bytes -= e->second.bytes->size();
            tile_cache.erase(e);
        }
    }
    std::array<float, DT_CROWD_MAX_QUERY_FILTER_TYPE> filter_scales{1.0f}; // crowd filter k: area_cost_scale (ADR-1231)
    int filter_count{1};
    float check_timer{0};
    std::unordered_map<Entity, Agent, ecs::EntityHash> agents;
    std::vector<Entity> scratch;
    std::future<std::shared_ptr<NavigationSystem::Cooked>> pending; // background build in flight

    void discard_pending() {
        if (pending.valid()) pending.wait();
        pending = {};
    }

    explicit Impl(NavigationSettings s) : settings(s) {
        filter.setIncludeFlags(kWalkFlag);
        filter.setExcludeFlags(0);
    }
    ~Impl() {
        discard_pending();
        release();
    }

    // Travel costs of the live mesh's area ids for queries and the crowd's path planning. Crowd
    // filter k serves agents whose area_cost_scale is filter_scales[k] (ADR-1231).
    static float scaled_cost(float cost, float scale) noexcept { return 1.0f + (std::max(cost, 1.0f) - 1.0f) * scale; }
    static float clamp_scale(float scale) noexcept { return std::isfinite(scale) ? std::clamp(scale, 0.0f, 100.0f) : 1.0f; }

    void fill_filter(dtQueryFilter& f, float scale) const {
        for (int i = 0; i < 64; ++i) f.setAreaCost(i, scaled_cost(area_costs[static_cast<std::size_t>(i)], scale));
    }

    void apply_area_costs(const std::array<float, 64>& costs) {
        area_costs = costs;
        fill_filter(filter, 1.0f);
        if (crowd)
            for (int k = 0; k < filter_count; ++k)
                if (dtQueryFilter* f = crowd->getEditableFilter(k)) fill_filter(*f, filter_scales[static_cast<std::size_t>(k)]);
    }

    // Crowd filter index for a cost scale: an existing one, a new one while fewer than 16 are in
    // use, otherwise the closest.
    int filter_for(float scale) {
        scale = clamp_scale(scale);
        int best = 0;
        for (int k = 0; k < filter_count; ++k) {
            if (std::fabs(filter_scales[static_cast<std::size_t>(k)] - scale) < 1e-4f) return k;
            if (std::fabs(filter_scales[static_cast<std::size_t>(k)] - scale) < std::fabs(filter_scales[static_cast<std::size_t>(best)] - scale)) best = k;
        }
        if (filter_count >= DT_CROWD_MAX_QUERY_FILTER_TYPE) return best;
        const int k = filter_count++;
        filter_scales[static_cast<std::size_t>(k)] = scale;
        if (crowd)
            if (dtQueryFilter* f = crowd->getEditableFilter(k)) fill_filter(*f, scale);
        return k;
    }

    [[nodiscard]] bool has_area_costs() const {
        return std::any_of(area_costs.begin(), area_costs.end(), [](float c) { return c > 1.0f; });
    }

    void release() {
        dtFreeCrowd(crowd);
        dtFreeNavMeshQuery(query);
        dtFreeNavMesh(mesh);
        crowd = nullptr, query = nullptr, mesh = nullptr;
        for (auto& [e, a] : agents) {
            a.idx = -1;
            if (a.crossing) a.crossing->ghost = -1;
        }
    }

    [[nodiscard]] dtPolyRef nearest_poly(math::Vec3 p, math::Vec3 extent, float* out) const {
        if (!query) return 0;
        const float half[3]{extent.x, extent.y, extent.z};
        dtPolyRef ref = 0;
        if (dtStatusFailed(query->findNearestPoly(&p.x, half, &filter, &ref, out))) return 0;
        return ref;
    }

    [[nodiscard]] dtCrowdAgentParams agent_params(const NavAgentComponent& a) {
        dtCrowdAgentParams p{};
        p.radius = std::max(a.radius, 0.01f);
        p.height = std::max(a.height, 0.05f);
        p.maxAcceleration = std::max(a.acceleration, 0.0f);
        p.maxSpeed = std::max(a.speed, 0.0f);
        p.collisionQueryRange = p.radius * 12.0f;
        p.pathOptimizationRange = p.radius * 30.0f;
        p.updateFlags = DT_CROWD_ANTICIPATE_TURNS | DT_CROWD_OPTIMIZE_TOPO;
        // Visibility shortcuts raycast straight ahead and ignore area costs (ADR-1229): only use them
        // on meshes where every walkable area costs the same.
        if (!has_area_costs() || clamp_scale(a.area_cost_scale) == 0.0f) p.updateFlags |= DT_CROWD_OPTIMIZE_VIS;
        p.queryFilterType = static_cast<unsigned char>(filter_for(a.area_cost_scale));
        if (a.avoidance) p.updateFlags |= DT_CROWD_OBSTACLE_AVOIDANCE | DT_CROWD_SEPARATION;
        p.obstacleAvoidanceType = 3;
        p.separationWeight = a.avoidance ? 2.0f : 0.0f;
        return p;
    }

    // Position on the navmesh corresponding to the entity's origin.
    static math::Vec3 nav_position(Scene& scene, Entity e, const Agent& a) {
        math::Vec3 p = scene.world_matrix(e).transform_point({});
        if (!a.character) p.y -= a.params.base_offset;
        return p;
    }

    bool add_to_crowd(Scene& scene, Entity e, Agent& a) {
        if (!crowd || a.crossing) return false; // rejoins the crowd at the link's far end
        const math::Vec3 p = nav_position(scene, e, a);
        float snapped[3];
        if (!nearest_poly(p, {2, 4, 2}, snapped)) return false;
        const dtCrowdAgentParams params = agent_params(a.params);
        a.idx = crowd->addAgent(snapped, &params);
        if (a.idx < 0) return false;
        a.written = scene.world_matrix(e).transform_point({});
        if (a.has_destination && !a.reached && a.waiting_link.is_null()) request(a);
        return true;
    }

    void remove_from_crowd(Agent& a) {
        if (crowd && a.idx >= 0) {
            (crowd->*crowd_anims())[a.idx].active = false; // see crowd_anims above
            crowd->removeAgent(a.idx);
        }
        a.idx = -1;
        drop_ghost(a);
    }

    // The crossing agent's stand-in (ADR-1464). It sits in the crowd in the off-mesh state with no
    // animation, so dtCrowd neither moves nor steers it but lists it as a neighbour of walking agents
    // (their avoidance, separation and collision push-apart all see it).
    void place_ghost(Agent& a, math::Vec3 p, float dt) {
        if (!crowd || !a.crossing) return;
        Agent::Crossing& c = *a.crossing;
        if (c.ghost < 0) {
            dtCrowdAgentParams params = agent_params(a.params);
            params.updateFlags = 0;
            params.maxSpeed = 0;
            params.separationWeight = 0;
            c.ghost = crowd->addAgent(&p.x, &params);
            if (c.ghost < 0) return; // crowd full: nobody avoids this crossing
            (crowd->*crowd_anims())[c.ghost].active = false;
            c.last = p;
        }
        dtCrowdAgent* g = crowd->getEditableAgent(c.ghost);
        g->state = DT_CROWDAGENT_STATE_OFFMESH;
        const math::Vec3 v = dt > 0 ? (p - c.last) * (1.0f / dt) : math::Vec3{};
        dtVcopy(g->npos, &p.x);
        dtVset(g->vel, v.x, 0, v.z);
        dtVcopy(g->dvel, g->vel);
        dtVset(g->nvel, v.x, 0, v.z);
        c.last = p;
    }

    void drop_ghost(Agent& a) {
        if (!a.crossing || a.crossing->ghost < 0) return;
        if (crowd) {
            (crowd->*crowd_anims())[a.crossing->ghost].active = false;
            crowd->removeAgent(a.crossing->ghost);
        }
        a.crossing->ghost = -1;
    }

    bool request(Agent& a) {
        if (!crowd || a.idx < 0) return false;
        float target[3];
        const dtPolyRef ref = nearest_poly(a.destination, {2, 4, 2}, target);
        if (!ref) return false;
        return crowd->requestMoveTarget(a.idx, ref, target);
    }
};

NavigationSystem::NavigationSystem(NavigationSettings settings) : impl_(std::make_unique<Impl>(settings)) {}
NavigationSystem::~NavigationSystem() = default;

bool NavigationSystem::valid() const noexcept { return impl_->mesh != nullptr; }

Status NavigationSystem::build_self(Scene& scene) {
    GAMUT_PROFILE_SCOPE("navigation.build");
    Impl& im = *impl_;
    im.discard_pending(); // a synchronous build supersedes a background one
    stats_.building = false;
    BuildJob job = gather(scene);
    return install(scene, cook(std::move(job)));
}

NavigationSystem::BuildJob NavigationSystem::gather(Scene& scene) {
    Impl& im = *impl_;
    BuildJob job;
    job.t0 = std::chrono::steady_clock::now();
    const NavMeshSurfaceComponent* found = surface_of(scene, im.type);
    job.surface = found ? *found : NavMeshSurfaceComponent{};
    const NavMeshSurfaceComponent& s = job.surface;
    im.signature = geometry_signature(scene, s);
    Geometry& geo = *job.geo;
    each_static_collider(scene, s.layer_mask,
                         [&](Entity e, const physics::ColliderComponent& c, bool kinematic, const physics::CollisionMesh* mesh) {
        geo.begin_source();
        if (kinematic) add_bound(geo, upright_bound(scene.world_matrix(e), c, mesh));
        else add_collider(geo, scene.world_matrix(e), c, mesh);
        geo.end_source();
    });
    each_static_heightfield(scene, s.layer_mask, [&](Entity e, const physics::StaticHeightfieldComponent& c) {
        geo.begin_source();
        add_heightfield(geo, rigid(scene.world_matrix(e)), c);
        geo.end_source();
    });
    scene.world().each<NavLinkComponent>([&](Entity e, NavLinkComponent& l) {
        if (!l.enabled) return;
        const math::Mat4 m = scene.world_matrix(e);
        const math::Vec3 a = m.transform_point(l.start), b = m.transform_point(l.end);
        Geometry::Link link{{a.x, a.y, a.z}, {b.x, b.y, b.z}, std::max(l.radius, 0.05f), l.bidirectional, 0,
                            std::isfinite(l.cost) ? std::max(l.cost, 1.0f) : 1.0f};
        Hasher hl;
        hl.bytes(link.a, sizeof link.a), hl.bytes(link.b, sizeof link.b), hl.value(link.radius), hl.value(link.bidirectional);
        link.hash = hl.h;
        geo.links.push_back(link);
    });
    stats_.links = static_cast<std::uint32_t>(geo.links.size());
    gather_areas(scene, geo);
    stats_.areas = static_cast<std::uint32_t>(geo.areas.size());
    gather_obstacles(scene, s, geo);
    stats_.obstacles = static_cast<std::uint32_t>(geo.obstacles.size());
    ++stats_.builds;
    // A streaming extent (ADR-2706) fixes the grid over the whole world, whatever cells are loaded.
    const bool streaming = im.extent && im.extent->valid() && !geo.tris.empty();
    if (streaming) {
        geo.bmin[0] = std::min(geo.bmin[0], im.extent->min.x), geo.bmax[0] = std::max(geo.bmax[0], im.extent->max.x);
        geo.bmin[2] = std::min(geo.bmin[2], im.extent->min.z), geo.bmax[2] = std::max(geo.bmax[2], im.extent->max.z);
    }
    if (streaming || wants_tiles(geo, s)) {
        const rcConfig cfg = make_grid_config(geo, s, true);
        job.layout = make_tile_layout(geo, s, cfg);
        job.hashes = tile_hashes(geo, job.layout, &job.geo_hashes, &job.obstacle_tiles);
        // A changed cost table renumbers area ids, so tiles kept from the live mesh would mean
        // other costs: cook every tile then.
        job.incremental = im.mesh && job.layout.same_grid(im.layout) && im.hashes.size() == job.hashes.size() &&
                          geo.area_costs == im.area_costs;
        for (int i = 0; i < job.layout.count(); ++i)
            if (!job.incremental || job.hashes[static_cast<std::size_t>(i)] != im.hashes[static_cast<std::size_t>(i)])
                job.build.push_back(i);
        // Cached heightfields stay valid for any build on the same grid, incremental or not.
        if (im.mesh && job.layout.same_grid(im.layout) && im.carve_cache.size() == job.hashes.size()) job.cache = im.carve_cache;
        if (im.settings.tile_cache_bytes > 0) {
            job.keys.resize(job.build.size());
            job.reuse.resize(job.build.size());
            for (std::size_t i = 0; i < job.build.size(); ++i) {
                const int t = job.build[i];
                job.keys[i] = tile_cache_key(job.layout, t, job.hashes[static_cast<std::size_t>(t)], geo.area_costs);
                if (auto it = im.tile_cache.find(job.keys[i]); it != im.tile_cache.end()) {
                    it->second.used = ++im.tile_cache_tick;
                    job.reuse[i] = it->second.bytes;
                }
            }
        }
        const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        job.threads = im.settings.build_threads ? im.settings.build_threads : std::min(hw, 8u);
    }
    return job;
}

namespace {

// One tile of a tiled navmesh: the triangles overlapping it (with the border) through the Recast
// pipeline into Detour tile data. Thread-safe (own context and buffers).
// `cached`, when given, is the tile's heightfield from an earlier build of the same geometry: the
// voxelisation is skipped (ADR-2604). With `keep`, the freshly eroded heightfield is copied into it.
bool build_tile(const Geometry& geo, const std::vector<int>& tris, const NavMeshSurfaceComponent& s, const TileLayout& L,
                int tx, int tz, unsigned char** data, int* size, std::string& error, const rcCompactHeightfield* cached = nullptr,
                std::shared_ptr<const rcCompactHeightfield>* keep = nullptr) {
    *data = nullptr;
    *size = 0;
    if (tris.empty() && !cached) return true;
    rcConfig cfg = make_grid_config(geo, s, true);
    cfg.cs = L.cs;
    cfg.walkableRadius = math::ceil_to_int(std::max(s.agent_radius, 0.0f) / cfg.cs, 0, kMaxAgentCells);
    cfg.maxEdgeLen = static_cast<int>(12.0f / cfg.cs);
    cfg.detailSampleDist = cfg.cs * 6.0f;
    cfg.tileSize = L.tile_cells;
    cfg.borderSize = L.border;
    cfg.width = cfg.height = L.tile_cells + 2 * L.border;
    float bmin[2], bmax[2];
    tile_bounds(L, tx, tz, bmin, bmax);
    cfg.bmin[0] = bmin[0], cfg.bmin[2] = bmin[1];
    cfg.bmax[0] = bmax[0], cfg.bmax[2] = bmax[1];
    rcContext ctx(false);
    struct Owned {
        rcHeightfield* hf{nullptr};
        rcCompactHeightfield* chf{nullptr};
        rcContourSet* cset{nullptr};
        rcPolyMesh* pmesh{nullptr};
        rcPolyMeshDetail* dmesh{nullptr};
        ~Owned() {
            rcFreeHeightField(hf);
            rcFreeCompactHeightfield(chf);
            rcFreeContourSet(cset);
            rcFreePolyMesh(pmesh);
            rcFreePolyMeshDetail(dmesh);
        }
    } o;
    auto fail = [&](const char* what) {
        error = std::string("navmesh tile ") + std::to_string(tx) + "," + std::to_string(tz) + " failed: " + what;
        return false;
    };
    if (cached) {
        o.chf = copy_chf(*cached);
        if (!o.chf) return fail("out of memory copying the cached heightfield");
    } else {
        const int nverts = static_cast<int>(geo.verts.size() / 3), ntris = static_cast<int>(tris.size() / 3);
        o.hf = rcAllocHeightfield();
        if (!o.hf || !rcCreateHeightfield(&ctx, *o.hf, cfg.width, cfg.height, cfg.bmin, cfg.bmax, cfg.cs, cfg.ch)) return fail("heightfield");
        std::vector<unsigned char> areas(static_cast<std::size_t>(ntris), 0);
        rcMarkWalkableTriangles(&ctx, cfg.walkableSlopeAngle, geo.verts.data(), nverts, tris.data(), ntris, areas.data());
        if (!rcRasterizeTriangles(&ctx, geo.verts.data(), nverts, tris.data(), areas.data(), ntris, *o.hf, cfg.walkableClimb))
            return fail("rasterize");
        rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *o.hf);
        rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *o.hf);
        rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *o.hf);
        o.chf = rcAllocCompactHeightfield();
        if (!o.chf || !rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *o.hf, *o.chf))
            return fail("compact heightfield");
        rcFreeHeightField(o.hf);
        o.hf = nullptr;
        if (!rcErodeWalkableArea(&ctx, cfg.walkableRadius, *o.chf)) return fail("erode");
        if (keep) {
            if (rcCompactHeightfield* copy = copy_chf(*o.chf))
                *keep = std::shared_ptr<const rcCompactHeightfield>(copy, [](const rcCompactHeightfield* p) {
                    rcFreeCompactHeightfield(const_cast<rcCompactHeightfield*>(p));
                });
        }
    }
    mark_areas(ctx, geo, *o.chf);
    if (!rcBuildDistanceField(&ctx, *o.chf)) return fail("distance field");
    if (!rcBuildRegions(&ctx, *o.chf, cfg.borderSize, cfg.minRegionArea, cfg.mergeRegionArea)) return fail("regions");
    o.cset = rcAllocContourSet();
    if (!o.cset || !rcBuildContours(&ctx, *o.chf, cfg.maxSimplificationError, cfg.maxEdgeLen, *o.cset)) return fail("contours");
    if (o.cset->nconts == 0) return true;
    o.pmesh = rcAllocPolyMesh();
    if (!o.pmesh || !rcBuildPolyMesh(&ctx, *o.cset, cfg.maxVertsPerPoly, *o.pmesh)) return fail("polygon mesh");
    o.dmesh = rcAllocPolyMeshDetail();
    if (!o.dmesh || !rcBuildPolyMeshDetail(&ctx, *o.pmesh, *o.chf, cfg.detailSampleDist, cfg.detailSampleMaxError, *o.dmesh))
        return fail("detail mesh");
    if (o.pmesh->npolys == 0) return true;
    if (o.pmesh->nverts >= 0xffff) return fail("too many vertices (lower tile_size)");
    for (int i = 0; i < o.pmesh->npolys; ++i)
        if (o.pmesh->areas[i] != RC_NULL_AREA) o.pmesh->flags[i] = kWalkFlag;
    dtNavMeshCreateParams p{};
    p.verts = o.pmesh->verts;
    p.vertCount = o.pmesh->nverts;
    p.polys = o.pmesh->polys;
    p.polyAreas = o.pmesh->areas;
    p.polyFlags = o.pmesh->flags;
    p.polyCount = o.pmesh->npolys;
    p.nvp = o.pmesh->nvp;
    p.detailMeshes = o.dmesh->meshes;
    p.detailVerts = o.dmesh->verts;
    p.detailVertsCount = o.dmesh->nverts;
    p.detailTris = o.dmesh->tris;
    p.detailTriCount = o.dmesh->ntris;
    p.walkableHeight = s.agent_height;
    p.walkableRadius = s.agent_radius;
    p.walkableClimb = s.max_climb;
    p.tileX = tx;
    p.tileY = tz;
    p.tileLayer = 0;
    rcVcopy(p.bmin, o.pmesh->bmin);
    rcVcopy(p.bmax, o.pmesh->bmax);
    p.cs = cfg.cs;
    p.ch = cfg.ch;
    p.buildBvTree = true;
    const LinkParams links(geo);
    links.apply(p);
    if (!dtCreateNavMeshData(&p, data, size)) return fail("detour data");
    return true;
}

} // namespace

// Cooks the job's tiles on up to `threads` threads. Triangles are bucketed per tile first, so each
// tile rasterizes only what overlaps it.
std::shared_ptr<NavigationSystem::Cooked> NavigationSystem::cook_tiles(BuildJob job, std::shared_ptr<Cooked> out) {
    const Geometry& geo = *job.geo;
    const TileLayout& L = job.layout;
    out->layout = L;
    out->hashes = job.hashes;
    out->geo_hashes = job.geo_hashes;
    out->obstacle_tiles = job.obstacle_tiles;
    out->incremental = job.incremental;
    // Tiles whose geometry is unchanged since their heightfield was cached skip voxelisation.
    std::vector<const rcCompactHeightfield*> cached(job.build.size(), nullptr);
    for (std::size_t i = 0; i < job.build.size(); ++i) {
        const auto t = static_cast<std::size_t>(job.build[i]);
        if (t < job.cache.size() && job.cache[t].chf && t < job.geo_hashes.size() && job.cache[t].geo_hash == job.geo_hashes[t])
            cached[i] = job.cache[t].chf.get();
    }
    std::vector<int> slot(static_cast<std::size_t>(L.count()), -1);
    const auto reused = [&](std::size_t i) { return i < job.reuse.size() && job.reuse[i]; };
    for (std::size_t i = 0; i < job.build.size(); ++i)
        if (!cached[i] && !reused(i)) slot[static_cast<std::size_t>(job.build[i])] = static_cast<int>(i);
    std::vector<std::vector<int>> buckets(job.build.size());
    const int ntris = geo.triangle_count();
    for (int t = 0; t < ntris; ++t) {
        const int* idx = &geo.tris[static_cast<std::size_t>(t) * 3];
        float mnx = FLT_MAX, mnz = FLT_MAX, mxx = -FLT_MAX, mxz = -FLT_MAX;
        for (int k = 0; k < 3; ++k) {
            const float* v = &geo.verts[static_cast<std::size_t>(idx[k]) * 3];
            mnx = std::min(mnx, v[0]), mxx = std::max(mxx, v[0]);
            mnz = std::min(mnz, v[2]), mxz = std::max(mxz, v[2]);
        }
        int x0, z0, x1, z1;
        tile_range(L, mnx, mnz, mxx, mxz, x0, z0, x1, z1);
        for (int z = z0; z <= z1; ++z)
            for (int x = x0; x <= x1; ++x) {
                const int sl = slot[static_cast<std::size_t>(z) * static_cast<std::size_t>(L.tw) + static_cast<std::size_t>(x)];
                if (sl >= 0) buckets[static_cast<std::size_t>(sl)].insert(buckets[static_cast<std::size_t>(sl)].end(), idx, idx + 3);
            }
    }
    out->tiles.resize(job.build.size());
    std::vector<std::string> errors(job.build.size());
    std::atomic<std::size_t> next{0};
    auto worker = [&] {
        for (std::size_t i = next.fetch_add(1); i < job.build.size(); i = next.fetch_add(1)) {
            Cooked::Tile& t = out->tiles[i];
            t.x = job.build[i] % L.tw;
            t.z = job.build[i] / L.tw;
            if (i < job.keys.size()) t.key = job.keys[i];
            if (reused(i)) { // cooked before with this exact content (ADR-2706)
                const std::vector<unsigned char>& b = *job.reuse[i];
                t.data = static_cast<unsigned char*>(dtAlloc(static_cast<int>(b.size()), DT_ALLOC_PERM));
                if (t.data) {
                    std::memcpy(t.data, b.data(), b.size());
                    t.size = static_cast<int>(b.size());
                    t.reused = true;
                    continue;
                }
            }
            const auto idx = static_cast<std::size_t>(job.build[i]);
            const bool under_obstacle = idx < job.obstacle_tiles.size() && job.obstacle_tiles[idx];
            t.carved = cached[i] != nullptr;
            (void)build_tile(geo, buckets[i], job.surface, L, t.x, t.z, &t.data, &t.size, errors[i], cached[i],
                             under_obstacle && !cached[i] ? &t.keep : nullptr);
        }
    };
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
    const unsigned n = 1; // ADR-0902: no threads in the web player
#else
    const unsigned n = std::clamp<unsigned>(job.threads, 1u, static_cast<unsigned>(std::max<std::size_t>(job.build.size(), 1)));
#endif
    std::vector<std::thread> pool;
    for (unsigned i = 1; i < n; ++i) pool.emplace_back(worker);
    worker();
    for (std::thread& th : pool) th.join();
    for (const std::string& e : errors)
        if (!e.empty()) {
            out->error = e;
            break;
        }
    return out;
}

// Recast/Detour pipeline on gathered geometry. Touches no scene or system state, so it may run on a
// worker thread.
std::shared_ptr<NavigationSystem::Cooked> NavigationSystem::cook(BuildJob job) {
    auto out = std::make_shared<Cooked>();
    out->surface = job.surface;
    out->t0 = job.t0;
    const Geometry& geo = *job.geo;
    out->area_costs = geo.area_costs;
    const NavMeshSurfaceComponent& s = job.surface;
    out->source_triangles = static_cast<std::uint32_t>(geo.triangle_count());
    if (geo.tris.empty()) return out; // nothing to walk on: queries fail, agents stay put
    if (job.layout.tiled) return cook_tiles(std::move(job), std::move(out));

    rcConfig cfg = make_grid_config(geo, s);
    rcContext ctx(false);
    struct Owned {
        rcHeightfield* hf{nullptr};
        rcCompactHeightfield* chf{nullptr};
        rcContourSet* cset{nullptr};
        rcPolyMesh* pmesh{nullptr};
        rcPolyMeshDetail* dmesh{nullptr};
        ~Owned() {
            rcFreeHeightField(hf);
            rcFreeCompactHeightfield(chf);
            rcFreeContourSet(cset);
            rcFreePolyMesh(pmesh);
            rcFreePolyMeshDetail(dmesh);
        }
    } o;
    auto fail = [&](const char* what) {
        out->error = std::string("navmesh build failed: ") + what;
        return out;
    };
    const int nverts = static_cast<int>(geo.verts.size() / 3), ntris = geo.triangle_count();
    o.hf = rcAllocHeightfield();
    if (!o.hf || !rcCreateHeightfield(&ctx, *o.hf, cfg.width, cfg.height, cfg.bmin, cfg.bmax, cfg.cs, cfg.ch))
        return fail("heightfield");
    std::vector<unsigned char> areas(static_cast<std::size_t>(ntris), 0);
    rcMarkWalkableTriangles(&ctx, cfg.walkableSlopeAngle, geo.verts.data(), nverts, geo.tris.data(), ntris, areas.data());
    if (!rcRasterizeTriangles(&ctx, geo.verts.data(), nverts, geo.tris.data(), areas.data(), ntris, *o.hf, cfg.walkableClimb))
        return fail("rasterize");
    rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *o.hf);
    rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *o.hf);
    rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *o.hf);
    o.chf = rcAllocCompactHeightfield();
    if (!o.chf || !rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *o.hf, *o.chf))
        return fail("compact heightfield");
    rcFreeHeightField(o.hf);
    o.hf = nullptr; // the span heightfield is the largest allocation; free it early
    if (!rcErodeWalkableArea(&ctx, cfg.walkableRadius, *o.chf)) return fail("erode");
    mark_areas(ctx, geo, *o.chf);
    if (!rcBuildDistanceField(&ctx, *o.chf)) return fail("distance field");
    if (!rcBuildRegions(&ctx, *o.chf, 0, cfg.minRegionArea, cfg.mergeRegionArea)) return fail("regions");
    o.cset = rcAllocContourSet();
    if (!o.cset || !rcBuildContours(&ctx, *o.chf, cfg.maxSimplificationError, cfg.maxEdgeLen, *o.cset)) return fail("contours");
    o.pmesh = rcAllocPolyMesh();
    if (!o.pmesh || !rcBuildPolyMesh(&ctx, *o.cset, cfg.maxVertsPerPoly, *o.pmesh)) return fail("polygon mesh");
    o.dmesh = rcAllocPolyMeshDetail();
    if (!o.dmesh || !rcBuildPolyMeshDetail(&ctx, *o.pmesh, *o.chf, cfg.detailSampleDist, cfg.detailSampleMaxError, *o.dmesh))
        return fail("detail mesh");
    if (o.pmesh->npolys == 0) return out; // geometry exists but nothing is walkable for this agent size
    if (o.pmesh->nverts >= 0xffff) return fail("too many vertices for a single tile (increase cell_size)");
    for (int i = 0; i < o.pmesh->npolys; ++i) {
        if (o.pmesh->areas[i] != RC_NULL_AREA) o.pmesh->flags[i] = kWalkFlag;
    }

    dtNavMeshCreateParams p{};
    p.verts = o.pmesh->verts;
    p.vertCount = o.pmesh->nverts;
    p.polys = o.pmesh->polys;
    p.polyAreas = o.pmesh->areas;
    p.polyFlags = o.pmesh->flags;
    p.polyCount = o.pmesh->npolys;
    p.nvp = o.pmesh->nvp;
    p.detailMeshes = o.dmesh->meshes;
    p.detailVerts = o.dmesh->verts;
    p.detailVertsCount = o.dmesh->nverts;
    p.detailTris = o.dmesh->tris;
    p.detailTriCount = o.dmesh->ntris;
    p.walkableHeight = s.agent_height;
    p.walkableRadius = s.agent_radius;
    p.walkableClimb = s.max_climb;
    rcVcopy(p.bmin, o.pmesh->bmin);
    rcVcopy(p.bmax, o.pmesh->bmax);
    p.cs = cfg.cs;
    p.ch = cfg.ch;
    p.buildBvTree = true;
    const LinkParams links(geo);
    links.apply(p);
    if (!dtCreateNavMeshData(&p, &out->data, &out->size)) return fail("detour data");
    out->polygons = static_cast<std::uint32_t>(o.pmesh->npolys);
    out->vertices = static_cast<std::uint32_t>(o.pmesh->nverts);
    return out;
}

// Replaces the live navmesh with a cooked one (main thread).
Status NavigationSystem::install(Scene& scene, std::shared_ptr<Cooked> c) {
    Impl& im = *impl_;
    im.surface = c->surface;
    stats_.source_triangles = c->source_triangles;
    if (c->layout.tiled && c->error.empty()) return install_tiles(scene, std::move(c));
    im.release();
    stats_.valid = false;
    stats_.polygons = stats_.vertices = 0;
    auto finish = [&] {
        stats_.build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c->t0).count();
    };
    auto fail = [&](std::string what) -> Status {
        finish();
        return Error{ErrorCode::Unknown, std::move(what)};
    };
    if (!c->error.empty()) return fail(c->error);
    im.layout = {};
    im.hashes.clear();
    im.carve_cache.clear(); // single-tile meshes have no obstacles (those force tiles) and no cache
    im.carve_bytes = 0;
    stats_.cached_tiles = 0, stats_.cache_bytes = 0, stats_.tiles_carved = 0;
    stats_.tiles = c->data ? 1 : 0;
    stats_.tiles_rebuilt = stats_.tiles;
    if (!c->data) {
        finish();
        return {};
    }
    im.mesh = dtAllocNavMesh();
    if (!im.mesh || dtStatusFailed(im.mesh->init(c->data, c->size, DT_TILE_FREE_DATA))) {
        im.release();
        return fail("navmesh build failed: detour init");
    }
    c->data = nullptr; // owned by the navmesh now
    return finish_install(scene, *c);
}

// Query and crowd on the live mesh, agents re-registered (shared by single-tile and tiled installs).
Status NavigationSystem::finish_install(Scene& scene, const Cooked& c) {
    Impl& im = *impl_;
    const NavMeshSurfaceComponent& s = im.surface;
    auto finish = [&] {
        stats_.build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c.t0).count();
    };
    auto fail = [&](std::string what) -> Status {
        finish();
        return Error{ErrorCode::Unknown, std::move(what)};
    };
    im.query = dtAllocNavMeshQuery();
    if (!im.query || dtStatusFailed(im.query->init(im.mesh, im.layout.tiled ? 16384 : 4096))) {
        im.release();
        return fail("navmesh build failed: query init");
    }
    im.crowd = dtAllocCrowd();
    float max_radius = s.agent_radius;
    scene.world().each<NavAgentComponent>([&](Entity, NavAgentComponent& a) {
        if (owns(a)) max_radius = std::max(max_radius, a.radius);
    });
    if (!im.crowd || !im.crowd->init(static_cast<int>(im.settings.max_agents), std::max(max_radius, 0.05f), im.mesh)) {
        im.release();
        return fail("navmesh build failed: crowd init");
    }
    // Avoidance quality presets (DetourCrowd sample values): low, medium, good, high.
    dtObstacleAvoidanceParams oa = *im.crowd->getObstacleAvoidanceParams(0);
    oa.velBias = 0.5f;
    oa.adaptiveDivs = 5, oa.adaptiveRings = 2, oa.adaptiveDepth = 1;
    im.crowd->setObstacleAvoidanceParams(0, &oa);
    oa.adaptiveDivs = 5, oa.adaptiveRings = 2, oa.adaptiveDepth = 2;
    im.crowd->setObstacleAvoidanceParams(1, &oa);
    oa.adaptiveDivs = 7, oa.adaptiveRings = 2, oa.adaptiveDepth = 3;
    im.crowd->setObstacleAvoidanceParams(2, &oa);
    oa.adaptiveDivs = 7, oa.adaptiveRings = 3, oa.adaptiveDepth = 3;
    im.crowd->setObstacleAvoidanceParams(3, &oa);
    im.apply_area_costs(c.area_costs);

    stats_.valid = true;
    stats_.polygons = c.polygons;
    stats_.vertices = c.vertices;
    // Re-register agents on the new mesh, keeping their destinations.
    for (auto& [e, a] : im.agents) {
        if (scene.world().alive(e)) (void)im.add_to_crowd(scene, e, a);
    }
    finish();
    return {};
}

// Installs a tiled build: swaps only the cooked tiles into the live mesh when the grid is
// unchanged (incremental), otherwise creates a new multi-tile mesh.
Status NavigationSystem::install_tiles(Scene& scene, std::shared_ptr<Cooked> c) {
    Impl& im = *impl_;
    const TileLayout& L = c->layout;
    auto count_mesh = [&] {
        c->polygons = c->vertices = 0;
        std::uint32_t tiles = 0;
        const dtNavMesh& m = *im.mesh;
        for (int t = 0; t < m.getMaxTiles(); ++t) {
            const dtMeshTile* tile = m.getTile(t);
            if (!tile || !tile->header) continue;
            ++tiles;
            c->polygons += static_cast<std::uint32_t>(tile->header->polyCount);
            c->vertices += static_cast<std::uint32_t>(tile->header->vertCount);
        }
        stats_.tiles = tiles;
    };
    auto add_tiles = [&]() -> bool {
        for (Cooked::Tile& t : c->tiles) {
            if (const dtTileRef ref = im.mesh->getTileRefAt(t.x, t.z, 0)) im.mesh->removeTile(ref, nullptr, nullptr);
            if (!t.data) continue;
            if (!t.reused && t.key) im.cache_tile(t.key, t.data, t.size); // ADR-2706
            if (dtStatusFailed(im.mesh->addTile(t.data, t.size, DT_TILE_FREE_DATA, 0, nullptr))) return false;
            t.data = nullptr; // owned by the navmesh
        }
        return true;
    };
    stats_.tiles_rebuilt = static_cast<std::uint32_t>(c->tiles.size());
    stats_.tiles_reused = static_cast<std::uint32_t>(std::count_if(c->tiles.begin(), c->tiles.end(), [](const Cooked::Tile& t) { return t.reused; }));
    const auto cache_stats = [&] {
        stats_.tile_cache_entries = static_cast<std::uint32_t>(im.tile_cache.size());
        stats_.tile_cache_bytes = im.tile_cache_bytes;
    };
    stats_.tiles_carved = static_cast<std::uint32_t>(std::count_if(c->tiles.begin(), c->tiles.end(), [](const Cooked::Tile& t) { return t.carved; }));
    // Carve cache (ADR-2604): keep the new heightfields of tiles under obstacles within the budget,
    // drop those no obstacle touches any more, and everything when the grid changed.
    const auto update_cache = [&] {
        if (im.carve_cache.size() != c->hashes.size()) {
            im.carve_cache.assign(c->hashes.size(), {});
            im.carve_bytes = 0;
        }
        for (std::size_t i = 0; i < im.carve_cache.size(); ++i)
            if (im.carve_cache[i].chf && (i >= c->obstacle_tiles.size() || !c->obstacle_tiles[i] ||
                                          im.carve_cache[i].geo_hash != c->geo_hashes[i])) {
                im.carve_bytes -= im.carve_cache[i].bytes;
                im.carve_cache[i] = {};
            }
        for (Cooked::Tile& t : c->tiles) {
            if (!t.keep) continue;
            const auto i = static_cast<std::size_t>(t.z) * static_cast<std::size_t>(L.tw) + static_cast<std::size_t>(t.x);
            const std::uint64_t bytes = chf_bytes(*t.keep);
            if (i >= im.carve_cache.size() || im.carve_bytes + bytes > im.settings.carve_cache_bytes) continue;
            if (im.carve_cache[i].chf) im.carve_bytes -= im.carve_cache[i].bytes;
            im.carve_cache[i] = {std::move(t.keep), c->geo_hashes[i], bytes};
            im.carve_bytes += bytes;
        }
        stats_.cached_tiles = static_cast<std::uint32_t>(
            std::count_if(im.carve_cache.begin(), im.carve_cache.end(), [](const CachedTile& e) { return e.chf != nullptr; }));
        stats_.cache_bytes = im.carve_bytes;
    };
    if (c->incremental && im.mesh && im.crowd && L.same_grid(im.layout)) {
        // Agents on swapped tiles hold stale polygon refs: re-register everyone on the patched mesh.
        for (auto& [e, a] : im.agents) im.remove_from_crowd(a);
        if (!add_tiles()) {
            im.signature = 0; // force a full rebuild next time
            return Error{ErrorCode::Unknown, "navmesh build failed: detour add tile"};
        }
        im.hashes = c->hashes;
        update_cache();
        cache_stats();
        im.apply_area_costs(c->area_costs);
        count_mesh();
        stats_.valid = true;
        stats_.polygons = c->polygons;
        stats_.vertices = c->vertices;
        for (auto& [e, a] : im.agents)
            if (scene.world().alive(e)) (void)im.add_to_crowd(scene, e, a);
        stats_.build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c->t0).count();
        return {};
    }
    if (c->incremental) im.signature = 0; // the grid changed while cooking: rebuild everything next check
    im.release();
    stats_.valid = false;
    stats_.polygons = stats_.vertices = 0;
    const bool same_cache_grid = L.same_grid(im.layout);
    im.layout = L;
    im.hashes = c->hashes;
    if (!same_cache_grid) im.carve_cache.clear();
    update_cache();
    im.mesh = dtAllocNavMesh();
    dtNavMeshParams params{};
    rcVcopy(params.orig, L.orig);
    params.tileWidth = L.tile_world;
    params.tileHeight = L.tile_world;
    params.maxTiles = L.count();
    params.maxPolys = L.max_polys;
    if (!im.mesh || dtStatusFailed(im.mesh->init(&params)) || !add_tiles()) {
        im.release();
        return Error{ErrorCode::Unknown, "navmesh build failed: detour tiled init"};
    }
    count_mesh();
    cache_stats();
    if (stats_.tiles == 0) { // nothing walkable anywhere
        im.release();
        stats_.build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - c->t0).count();
        return {};
    }
    return finish_install(scene, *c);
}

Status NavigationSystem::ensure_built_self(Scene& scene) {
    Impl& im = *impl_;
    if (im.pending.valid()) { // a background build is in flight: finish it now
        auto c = im.pending.get();
        stats_.building = false;
        if (auto st = install(scene, std::move(c)); !st) return st;
    }
    const NavMeshSurfaceComponent* found = surface_of(scene, im.type);
    const NavMeshSurfaceComponent s = found ? *found : NavMeshSurfaceComponent{};
    if (stats_.builds > 0 && geometry_signature(scene, s) == im.signature) return {};
    return build_self(scene);
}

Status NavigationSystem::ensure_built_async_self(Scene& scene) {
    Impl& im = *impl_;
    if (im.pending.valid()) {
        if (im.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return {};
        auto c = im.pending.get();
        stats_.building = false;
        const Status st = install(scene, std::move(c));
        if (st) GAMUT_LOG_INFO("navigation", "navmesh built in the background: {} polygons in {:.0f} ms", stats_.polygons, stats_.build_ms);
        return st;
    }
    const NavMeshSurfaceComponent* found = surface_of(scene, im.type);
    const NavMeshSurfaceComponent s = found ? *found : NavMeshSurfaceComponent{};
    if (stats_.builds > 0 && geometry_signature(scene, s) == im.signature) return {};
    GAMUT_PROFILE_SCOPE("navigation.build");
    BuildJob job = gather(scene);
    const rcConfig cfg = make_grid_config(*job.geo, job.surface);
    if (job.geo->tris.empty() || static_cast<double>(cfg.width) * cfg.height < im.settings.async_min_cells)
        return install(scene, cook(std::move(job)));
    // Large levels (a square kilometre of terrain takes seconds) cook on a worker thread; the
    // previous navmesh, if any, keeps answering queries until the new one is installed.
    stats_.building = true;
    im.pending = std::async(std::launch::async, [job = std::move(job)]() mutable { return cook(std::move(job)); });
    return {};
}

bool NavigationSystem::building() const noexcept { return impl_->pending.valid(); }

// Builds of the default system also create and build the other agent types' systems (ADR-2699).
Status NavigationSystem::build(Scene& scene) {
    Status st = build_self(scene);
    if (!impl_->type.empty()) return st;
    sync_agent_types(scene);
    for (auto& n : impl_->subs) {
        if (auto r = n->build(scene); !r && st) st = r;
    }
    return st;
}

Status NavigationSystem::ensure_built(Scene& scene) {
    Status st = ensure_built_self(scene);
    if (!impl_->type.empty()) return st;
    sync_agent_types(scene);
    for (auto& n : impl_->subs) {
        if (auto r = n->ensure_built(scene); !r && st) st = r;
    }
    return st;
}

Status NavigationSystem::ensure_built_async(Scene& scene) {
    Status st = ensure_built_async_self(scene);
    if (!impl_->type.empty()) return st;
    sync_agent_types(scene);
    for (auto& n : impl_->subs) {
        if (auto r = n->ensure_built_async(scene); !r && st) st = r;
    }
    return st;
}

void NavigationSystem::sync_agent_types(Scene& scene) {
    Impl& im = *impl_;
    if (!im.type.empty()) return;
    // Cheap check first: this runs every update and on agent calls.
    bool stale = false;
    std::size_t named = 0;
    scene.world().each<NavMeshSurfaceComponent>([&](Entity, NavMeshSurfaceComponent& s) {
        if (s.agent_type.empty()) return;
        ++named;
        if (!im.sub(s.agent_type)) stale = true;
    });
    if (!stale && named == im.subs.size()) return;
    std::vector<std::string> types;
    scene.world().each<NavMeshSurfaceComponent>([&](Entity, NavMeshSurfaceComponent& s) {
        if (!s.agent_type.empty()) types.push_back(s.agent_type);
    });
    std::sort(types.begin(), types.end());
    types.erase(std::unique(types.begin(), types.end()), types.end());
    std::vector<std::unique_ptr<NavigationSystem>> next;
    next.reserve(types.size());
    for (const std::string& t : types) {
        auto it = std::find_if(im.subs.begin(), im.subs.end(), [&](const auto& n) { return n->impl_->type == t; });
        if (it != im.subs.end()) {
            next.push_back(std::move(*it));
            continue;
        }
        auto n = std::make_unique<NavigationSystem>(im.settings);
        n->impl_->type = t;
        n->impl_->extent = im.extent;
        next.push_back(std::move(n));
    }
    // Systems of types no surface names any more go away; their agents fall back to this one.
    im.subs = std::move(next);
}

bool NavigationSystem::owns(const NavAgentComponent& agent) const noexcept {
    const Impl& im = *impl_;
    if (!im.type.empty()) return agent.agent_type == im.type;
    return agent.agent_type.empty() || !im.sub(agent.agent_type);
}

void NavigationSystem::set_streaming_extent(const std::optional<math::Aabb>& extent) {
    Impl& im = *impl_;
    const auto same = [](const std::optional<math::Aabb>& a, const std::optional<math::Aabb>& b) {
        if (a.has_value() != b.has_value()) return false;
        return !a || (a->min.x == b->min.x && a->min.z == b->min.z && a->max.x == b->max.x && a->max.z == b->max.z);
    };
    if (!same(im.extent, extent)) {
        im.extent = extent;
        im.signature = 0; // the grid changes: rebuild at the next check
    }
    for (auto& n : im.subs) n->set_streaming_extent(extent);
}

const std::optional<math::Aabb>& NavigationSystem::streaming_extent() const noexcept { return impl_->extent; }

std::string_view NavigationSystem::agent_type() const noexcept { return impl_->type; }

std::vector<std::string> NavigationSystem::agent_types() const {
    std::vector<std::string> out;
    for (const auto& n : impl_->subs) out.push_back(n->impl_->type);
    return out;
}

NavigationSystem& NavigationSystem::for_agent_type(std::string_view type) noexcept {
    if (type.empty() || !impl_->type.empty()) return *this;
    NavigationSystem* n = impl_->sub(type);
    return n ? *n : *this;
}

const NavigationSystem& NavigationSystem::for_agent_type(std::string_view type) const noexcept {
    if (type.empty() || !impl_->type.empty()) return *this;
    const NavigationSystem* n = impl_->sub(type);
    return n ? *n : *this;
}

NavigationSystem& NavigationSystem::for_agent(Scene& scene, Entity agent) noexcept {
    if (!impl_->type.empty() || !scene.world().alive(agent)) return *this;
    const auto* c = scene.world().get<NavAgentComponent>(agent);
    if (!c || c->agent_type.empty()) return *this;
    sync_agent_types(scene);
    return for_agent_type(c->agent_type);
}

std::optional<float> NavigationSystem::area_cost_at(math::Vec3 point, math::Vec3 extent) const {
    const Impl& im = *impl_;
    if (!im.mesh || !im.query) return std::nullopt;
    float snapped[3];
    const dtPolyRef ref = im.nearest_poly(point, extent, snapped);
    unsigned char area = 0;
    if (!ref || dtStatusFailed(im.mesh->getPolyArea(ref, &area))) return std::nullopt;
    return im.filter.getAreaCost(area);
}

bool NavigationSystem::find_path(math::Vec3 from, math::Vec3 to, std::vector<math::Vec3>& out, bool* partial, float area_cost_scale) const {
    out.clear();
    if (partial) *partial = false;
    const Impl& im = *impl_;
    float spos[3], epos[3];
    const dtPolyRef sref = im.nearest_poly(from, {2, 4, 2}, spos);
    const dtPolyRef eref = im.nearest_poly(to, {2, 4, 2}, epos);
    if (!sref || !eref) return false;
    dtPolyRef polys[kMaxPathPolys];
    int npolys = 0;
    dtQueryFilter scaled = im.filter;
    if (Impl::clamp_scale(area_cost_scale) != 1.0f) im.fill_filter(scaled, Impl::clamp_scale(area_cost_scale));
    if (dtStatusFailed(im.query->findPath(sref, eref, spos, epos, &scaled, polys, &npolys, kMaxPathPolys)) || npolys == 0)
        return false;
    float end[3];
    dtVcopy(end, epos);
    if (polys[npolys - 1] != eref) {
        if (partial) *partial = true;
        im.query->closestPointOnPoly(polys[npolys - 1], epos, end, nullptr);
    }
    float straight[kMaxPathPolys * 3];
    int nstraight = 0;
    if (dtStatusFailed(im.query->findStraightPath(spos, end, polys, npolys, straight, nullptr, nullptr, &nstraight,
                                                  kMaxPathPolys, 0)))
        return false;
    for (int i = 0; i < nstraight; ++i) out.push_back(vec(straight + 3 * i));
    return !out.empty();
}

std::optional<math::Vec3> NavigationSystem::nearest(math::Vec3 point, math::Vec3 extent) const {
    float p[3];
    if (!impl_->nearest_poly(point, extent, p)) return std::nullopt;
    return vec(p);
}

RaycastResult NavigationSystem::raycast(math::Vec3 from, math::Vec3 to) const {
    RaycastResult r;
    const Impl& im = *impl_;
    float spos[3];
    const dtPolyRef sref = im.nearest_poly(from, {2, 4, 2}, spos);
    if (!sref) {
        r.hit = true;
        r.point = from;
        return r;
    }
    float t = 0, normal[3]{0, 0, 0};
    dtPolyRef path[kMaxPathPolys];
    int npath = 0;
    if (dtStatusFailed(im.query->raycast(sref, spos, &to.x, &im.filter, &t, normal, path, &npath, kMaxPathPolys))) {
        r.hit = true;
        r.point = vec(spos);
        return r;
    }
    const math::Vec3 start = vec(spos);
    if (t >= 1.0f) {
        r.point = to;
        // Project the end onto the surface height.
        float h = to.y;
        if (npath > 0 && dtStatusSucceed(im.query->getPolyHeight(path[npath - 1], &to.x, &h))) r.point.y = h;
        return r;
    }
    r.hit = true;
    r.point = start + (to - start) * t;
    r.normal = vec(normal);
    return r;
}

std::optional<math::Vec3> NavigationSystem::random_point(std::uint32_t seed) const {
    const Impl& im = *impl_;
    if (!im.query) return std::nullopt;
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    std::mt19937 rng(seed);
    g_random = &rng;
    dtPolyRef ref = 0;
    float p[3];
    const dtStatus st = im.query->findRandomPoint(&im.filter, random_unit, &ref, p);
    g_random = nullptr;
    if (dtStatusFailed(st) || !ref) return std::nullopt;
    return vec(p);
}

bool NavigationSystem::set_destination(Scene& scene, Entity agent, math::Vec3 destination) {
    if (!scene.world().alive(agent) || !scene.world().has<NavAgentComponent>(agent)) return false;
    if (NavigationSystem& n = for_agent(scene, agent); &n != this) return n.set_destination(scene, agent, destination);
    if (!owns(*scene.world().get<NavAgentComponent>(agent))) return false;
    Impl& im = *impl_;
    if (!im.mesh) (void)ensure_built_self(scene);
    auto& a = im.agents[agent];
    a.params = *scene.world().get<NavAgentComponent>(agent);
    a.character = scene.world().has<physics::CharacterControllerComponent>(agent);
    a.destination = destination;
    a.has_destination = true;
    a.reached = false;
    a.waiting_link = a.reserved_link = Entity{}; // a new walk leaves any link queue (ADR-1457)
    if (a.crossing) return true; // asked for once the link is crossed
    if (a.idx < 0) return im.add_to_crowd(scene, agent, a) && a.idx >= 0;
    return im.request(a);
}

void NavigationSystem::stop(Scene& scene, Entity agent) {
    if (NavigationSystem& n = for_agent(scene, agent); &n != this) n.stop(scene, agent);
    Impl& im = *impl_;
    const auto it = im.agents.find(agent);
    if (it == im.agents.end()) return;
    it->second.has_destination = false;
    it->second.reached = false;
    it->second.waiting_link = it->second.reserved_link = Entity{};
    if (im.crowd && it->second.idx >= 0) im.crowd->resetMoveTarget(it->second.idx);
    if (it->second.character) {
        if (auto* w = physics::world_of(scene)) w->move_character(agent, {});
    }
}

AgentState NavigationSystem::agent_state(Entity agent) const {
    AgentState s;
    const Impl& im = *impl_;
    for (const auto& n : im.subs) {
        if (n->impl_->agents.contains(agent)) return n->agent_state(agent);
    }
    const auto it = im.agents.find(agent);
    if (it == im.agents.end()) return s;
    const auto& a = it->second;
    s.active = a.idx >= 0 && im.crowd;
    s.has_destination = a.has_destination;
    s.reached = a.reached;
    s.destination = a.destination;
    if (s.active) {
        const dtCrowdAgent* ca = im.crowd->getAgent(a.idx);
        s.velocity = vec(ca->vel);
        s.partial = ca->partial;
        s.remaining_distance = a.has_destination && !a.reached ? math::length(a.destination - vec(ca->npos)) : 0.0f;
        s.on_link = ca->state == DT_CROWDAGENT_STATE_OFFMESH;
    }
    if (!a.waiting_link.is_null()) {
        s.link_waiting = true;
        s.link = a.waiting_link;
    }
    if (a.crossing) {
        s.active = s.on_link = true;
        s.link = a.crossing->link;
        s.link_tag = a.crossing->tag;
        s.link_progress = a.crossing->duration > 0 ? std::clamp(a.crossing->t / a.crossing->duration, 0.0f, 1.0f) : 1.0f;
        s.remaining_distance = a.has_destination && !a.reached ? math::length(a.destination - a.crossing->to) : 0.0f;
    }
    return s;
}

void NavigationSystem::update(Scene& scene, float dt) {
    GAMUT_PROFILE_SCOPE("navigation.update");
    Impl& im = *impl_;
    if (im.type.empty()) {
        nav2d_.update(scene, dt);
        sync_agent_types(scene); // other agent types walk their own navmeshes (ADR-2699)
        for (auto& n : im.subs) n->update(scene, dt);
    }
    ecs::World& w = scene.world();
    stats_.agents = stats_.moving = 0;

    // Agents present in the scene.
    bool any_agents = false;
    w.each<NavAgentComponent>([&](Entity, NavAgentComponent& c) { any_agents = any_agents || owns(c); });
    // Build on first use, then rebuild periodically when static geometry changes. A navmesh that
    // only answers queries (scripts, AI, no agents) keeps being checked once built, so streamed
    // cells (ADR-2706) and edits reach it too; a scene nothing has asked for a navmesh stays free.
    const bool used = any_agents || !im.agents.empty();
    if (!used && stats_.builds == 0) return;
    im.check_timer -= dt;
    if ((used && stats_.builds == 0) || im.pending.valid() || (im.surface.auto_rebuild && im.check_timer <= 0)) {
        im.check_timer = im.settings.rebuild_check_interval;
        if (auto st = ensure_built_async_self(scene); !st) GAMUT_LOG_WARN("navigation", "{}", st.error().message);
    }
    if (!used) return;
    if (!im.crowd) return;

    // Drop agents whose entity or component disappeared.
    im.scratch.clear();
    for (auto& [e, a] : im.agents) {
        // ...or that now walk another agent type's navmesh.
        if (!w.alive(e) || !w.has<NavAgentComponent>(e) || !owns(*w.get<NavAgentComponent>(e))) im.scratch.push_back(e);
    }
    for (Entity e : im.scratch) {
        im.remove_from_crowd(im.agents[e]);
        im.agents.erase(e);
    }

    physics::PhysicsWorld* physics_world = physics::world_of(scene);
    // Register new agents, apply parameter edits and follow external moves (teleports, characters).
    w.each<NavAgentComponent>([&](Entity e, NavAgentComponent& c) {
        if (!owns(c)) return;
        auto& a = im.agents[e];
        const bool character = w.has<physics::CharacterControllerComponent>(e);
        if (a.crossing) {
            a.params = c;
            a.character = character;
            return;
        }
        if (a.idx < 0) {
            a.params = c;
            a.character = character;
            (void)im.add_to_crowd(scene, e, a);
            return;
        }
        if (!(a.params == c) || a.character != character) {
            a.params = c;
            a.character = character;
            const dtCrowdAgentParams p = im.agent_params(c);
            im.crowd->updateAgentParameters(a.idx, &p);
        }
        const math::Vec3 origin = scene.world_matrix(e).transform_point({});
        // Crossing a NavLink: Detour moves the agent, the entity follows (no external moves).
        if (im.crowd->getAgent(a.idx)->state == DT_CROWDAGENT_STATE_OFFMESH) return;
        if (math::length(origin - a.written) > 1e-3f) {
            dtCrowdAgent* ca = im.crowd->getEditableAgent(a.idx);
            const math::Vec3 target = Impl::nav_position(scene, e, a);
            const float drift = math::length(math::Vec3{target.x - ca->npos[0], 0, target.z - ca->npos[2]});
            if (a.character && drift < 1.0f && ca->corridor.getPathCount() > 0) {
                ca->corridor.movePosition(&target.x, im.query, &im.filter);
                dtVcopy(ca->npos, ca->corridor.getPos());
            } else {
                // Teleported (or far off the mesh): re-place it.
                im.remove_from_crowd(a);
                (void)im.add_to_crowd(scene, e, a);
            }
            a.written = origin;
        }
    });

    // Detour pushes agents apart within their whole collision range (12 radii) while the goal pull
    // fades over the last two radii, so two agents with goals a couple of metres apart settled
    // where the pushes balanced, short of both goals, and never arrived. Separation is for keeping
    // spacing on the way: drop it within slow-down range of the goal (collisions still keep agents
    // from overlapping).
    for (auto& [e, a] : im.agents) {
        if (a.idx < 0 || !a.params.avoidance) continue;
        dtCrowdAgent* ca = im.crowd->getEditableAgent(a.idx);
        if (!ca || ca->state != DT_CROWDAGENT_STATE_WALKING) continue;
        const bool heading = a.has_destination && !a.reached && ca->targetState == DT_CROWDAGENT_TARGET_VALID;
        const float near = 2.0f * ca->params.radius + std::max(a.params.stopping_distance, 0.0f);
        const bool arriving = heading && dtVdist2D(ca->npos, ca->targetPos) < near;
        if (arriving) ca->params.updateFlags &= static_cast<unsigned char>(~DT_CROWD_SEPARATION);
        else ca->params.updateFlags |= DT_CROWD_SEPARATION;
    }
    im.crowd->update(dt, nullptr);
    cross_links(scene, dt);

    // Arrival, then write positions/velocities back.
    for (auto& [e, a] : im.agents) {
        if (a.idx < 0) continue;
        ++stats_.agents;
        dtCrowdAgent* ca = im.crowd->getEditableAgent(a.idx);
        if (a.has_destination && !a.reached) {
            const math::Vec3 pos = vec(ca->npos);
            float goal[3];
            const math::Vec3 target = im.nearest_poly(a.destination, {2, 4, 2}, goal) ? vec(goal) : a.destination;
            const float dxz = math::length(math::Vec3{target.x - pos.x, 0, target.z - pos.z});
            const bool failed = ca->targetState == DT_CROWDAGENT_TARGET_FAILED;
            // Partial paths end at the closest reachable point: arrive at the corridor's end instead.
            const math::Vec3 end = vec(ca->corridor.getTarget());
            const bool at_partial_end = ca->partial && ca->targetState == DT_CROWDAGENT_TARGET_VALID &&
                                        math::length(math::Vec3{end.x - pos.x, 0, end.z - pos.z}) <= a.params.stopping_distance;
            if (dxz <= std::max(a.params.stopping_distance, 0.01f) || failed || at_partial_end) {
                a.reached = true;
                im.crowd->resetMoveTarget(a.idx);
                dtVset(ca->vel, 0, 0, 0);
                dtVset(ca->dvel, 0, 0, 0);
            }
        }
        const math::Vec3 vel = vec(ca->vel);
        const float speed_xz = std::sqrt(vel.x * vel.x + vel.z * vel.z);
        if (speed_xz > 0.01f) ++stats_.moving;

        auto* t = w.get<scene::Transform>(e);
        if (!t) continue;
        const bool on_link = ca->state == DT_CROWDAGENT_STATE_OFFMESH;
        if (a.character && !on_link) {
            if (physics_world) physics_world->move_character(e, a.reached || !a.has_destination ? math::Vec3{} : math::Vec3{vel.x, 0, vel.z});
        } else if (a.character) {
            // On a link the character is placed along it (the controller sees a teleport each frame).
            if (physics_world) physics_world->move_character(e, {});
            const math::Vec3 p = vec(ca->npos);
            const Entity parent = scene.parent(e);
            t->position = parent.is_null() ? p : math::inverse(scene.world_matrix(parent)).transform_point(p);
        } else {
            math::Vec3 p = vec(ca->npos);
            p.y += a.params.base_offset;
            const Entity parent = scene.parent(e);
            t->position = parent.is_null() ? p : math::inverse(scene.world_matrix(parent)).transform_point(p);
            a.written = p;
        }
        if (a.params.rotate && speed_xz > 0.05f && scene.parent(e).is_null()) {
            const float want = std::atan2(vel.x, vel.z);
            const float have = math::to_euler(t->rotation).y;
            const float max_step = a.params.turn_speed * (kPi / 180.0f) * dt;
            const float step = std::clamp(shortest_angle(have, want), -max_step, max_step);
            t->rotation = math::Quat::euler(0, have + step, 0);
        }
        if (a.character) a.written = scene.world_matrix(e).transform_point({});
    }
}

void NavigationSystem::cross_links(Scene& scene, float dt) {
    Impl& im = *impl_;
    ecs::World& w = scene.world();
    physics::PhysicsWorld* physics_world = physics::world_of(scene);
    const auto place = [&](Entity e, const Impl::Agent& a, math::Vec3 p) {
        auto* t = w.get<scene::Transform>(e);
        if (!t) return;
        if (a.character) {
            if (physics_world) physics_world->move_character(e, {});
        } else {
            p.y += a.params.base_offset;
        }
        const Entity parent = scene.parent(e);
        t->position = parent.is_null() ? p : math::inverse(scene.world_matrix(parent)).transform_point(p);
    };
    // Link capacity (ADR-1457). A place is held from release until the crossing starts (or for a
    // few seconds, if the agent's new path skips the link); queued agents go in arrival order.
    constexpr float kReserveSeconds = 3.0f;
    const auto capacity_of = [&](Entity le) -> std::uint32_t {
        const NavLinkComponent* l = w.alive(le) ? w.get<NavLinkComponent>(le) : nullptr;
        return l && l->enabled ? l->capacity : 0u;
    };
    const auto occupied = [&](Entity le, const Impl::Agent* except) {
        std::uint32_t n = 0;
        for (const auto& [oe, o] : im.agents) {
            if (&o == except) continue;
            if ((o.crossing && o.crossing->link == le) || o.reserved_link == le) ++n;
        }
        return n;
    };
    for (auto& [e, a] : im.agents) {
        if (a.reserved_link.is_null()) continue;
        a.reserved_time += dt;
        if (a.reserved_time > kReserveSeconds || !a.has_destination || a.reached) a.reserved_link = Entity{};
    }
    // Release queued agents one at a time, oldest first, until no link has room for its head.
    for (;;) {
        Impl::Agent* head = nullptr;
        for (auto& [e, a] : im.agents) {
            if (a.waiting_link.is_null()) continue;
            const std::uint32_t cap = capacity_of(a.waiting_link);
            if (cap != 0 && occupied(a.waiting_link, nullptr) >= cap) continue;
            bool first = true; // nobody queued for this link before it
            for (const auto& [oe, o] : im.agents)
                if (o.waiting_link == a.waiting_link && o.wait_seq < a.wait_seq) first = false;
            if (first && (!head || a.wait_seq < head->wait_seq)) head = &a;
        }
        if (!head) break;
        if (capacity_of(head->waiting_link) != 0) {
            head->reserved_link = head->waiting_link;
            head->reserved_time = 0;
        }
        head->waiting_link = Entity{};
        if (head->has_destination && !head->reached) (void)im.request(*head);
    }
    for (auto& [e, a] : im.agents) {
        // Detour has just started a link: take the agent out of the crowd and move it ourselves, so
        // the crossing can arc and take the link's own time (dtCrowd only lerps in a straight line).
        if (!a.crossing && a.idx >= 0 && im.crowd->getAgent(a.idx)->state == DT_CROWDAGENT_STATE_OFFMESH) {
            const math::Vec3 pos = vec(im.crowd->getAgent(a.idx)->npos);
            float best = std::numeric_limits<float>::max();
            Impl::Agent::Crossing c;
            w.each<NavLinkComponent>([&](Entity le, NavLinkComponent& l) {
                if (!l.enabled) return;
                const math::Mat4 m = scene.world_matrix(le);
                const math::Vec3 ends[2]{m.transform_point(l.start), m.transform_point(l.end)};
                for (int i = 0; i < (l.bidirectional ? 2 : 1); ++i) {
                    const float d = math::length(ends[i] - pos);
                    if (d >= best) continue;
                    best = d;
                    c.link = le;
                    c.tag = l.tag;
                    c.from = ends[i];
                    c.to = ends[1 - i];
                    c.arc = std::isfinite(l.arc_height) ? l.arc_height : 0.0f;
                    c.duration = std::isfinite(l.duration) ? std::max(l.duration, 0.0f) : 0.0f;
                }
            });
            if (c.link.is_null()) continue; // no link component (edited away): let Detour finish it
            if (const std::uint32_t cap = capacity_of(c.link); cap != 0 && a.reserved_link != c.link) {
                bool queued = false;
                for (const auto& [oe, o] : im.agents) queued |= &o != &a && o.waiting_link == c.link;
                if (queued || occupied(c.link, &a) >= cap) {
                    // Full: stand at the start, back in the crowd without a target, and queue.
                    im.remove_from_crowd(a);
                    a.waiting_link = c.link;
                    a.wait_seq = im.next_wait_seq++;
                    place(e, a, pos);
                    (void)im.add_to_crowd(scene, e, a);
                    a.written = scene.world_matrix(e).transform_point({});
                    continue;
                }
            }
            a.reserved_link = Entity{};
            if (c.duration <= 0) {
                const float dx = c.to.x - c.from.x, dz = c.to.z - c.from.z;
                c.duration = std::sqrt(dx * dx + dz * dz) / std::max(a.params.speed, 0.01f) * 0.5f;
            }
            c.init = pos;
            im.remove_from_crowd(a);
            a.crossing = std::move(c);
            im.place_ghost(a, pos, 0.0f);
            continue; // moves from the next frame, as Detour would
        }
        if (!a.crossing) continue;
        Impl::Agent::Crossing& c = *a.crossing;
        c.t += dt;
        if (c.t >= c.duration || !w.alive(e)) {
            const math::Vec3 end = c.to;
            im.drop_ghost(a);
            a.crossing.reset();
            place(e, a, end);
            (void)im.add_to_crowd(scene, e, a); // re-requests the destination from the far end
            continue;
        }
        // Like Detour: the first 15% steps onto the link's start, the rest crosses it.
        const float ta = c.duration * 0.15f;
        math::Vec3 p;
        if (c.t < ta) {
            p = c.init + (c.from - c.init) * (c.t / ta);
        } else {
            const float u = (c.t - ta) / (c.duration - ta);
            p = c.from + (c.to - c.from) * u;
            p.y += 4.0f * c.arc * u * (1.0f - u);
        }
        im.place_ghost(a, p, dt);
        place(e, a, p);
        a.written = scene.world_matrix(e).transform_point({});
    }
}

void NavigationSystem::debug_lines(std::vector<DebugLine>& out, bool include_paths) const {
    const Impl& im = *impl_;
    for (const auto& n : im.subs) n->debug_lines(out, include_paths); // other agent types (ADR-2699)
    if (!im.mesh) return;
    constexpr math::Color kEdge{0.2f, 0.75f, 1.0f, 1.0f};
    constexpr math::Color kInner{0.2f, 0.75f, 1.0f, 0.35f};
    constexpr math::Color kPath{1.0f, 0.85f, 0.2f, 1.0f};
    constexpr math::Color kCostEdge{1.0f, 0.55f, 0.15f, 1.0f}; // NavArea polygons (ADR-1229)
    constexpr math::Color kCostInner{1.0f, 0.55f, 0.15f, 0.35f};
    constexpr float kLift = 0.03f; // draw slightly above the surface to avoid z-fighting
    const dtNavMesh& mesh = *im.mesh;
    for (int t = 0; t < mesh.getMaxTiles(); ++t) {
        const dtMeshTile* tile = mesh.getTile(t);
        if (!tile || !tile->header) continue;
        for (int i = 0; i < tile->header->polyCount; ++i) {
            const dtPoly& poly = tile->polys[i];
            if (poly.getType() == DT_POLYTYPE_OFFMESH_CONNECTION) continue;
            for (int j = 0; j < poly.vertCount; ++j) {
                const int k = (j + 1) % poly.vertCount;
                // Each internal edge is shared by two polygons: draw it once.
                const int nei = poly.neis[j];
                const bool boundary = nei == 0 || (nei & DT_EXT_LINK);
                if (!boundary && nei - 1 < i) continue;
                math::Vec3 a = vec(&tile->verts[poly.verts[j] * 3]), b = vec(&tile->verts[poly.verts[k] * 3]);
                a.y += kLift, b.y += kLift;
                const bool costly = im.filter.getAreaCost(poly.getArea()) > 1.0f;
                out.push_back({a, b, boundary ? (costly ? kCostEdge : kEdge) : (costly ? kCostInner : kInner)});
            }
        }
    }
    constexpr math::Color kLink{0.95f, 0.45f, 1.0f, 1.0f};
    for (int t = 0; t < mesh.getMaxTiles(); ++t) { // NavLinks as arcs with a mark at the start
        const dtMeshTile* tile = mesh.getTile(t);
        if (!tile || !tile->header) continue;
        for (int i = 0; i < tile->header->offMeshConCount; ++i) {
            const dtOffMeshConnection& con = tile->offMeshCons[i];
            const math::Vec3 a = vec(&con.pos[0]), b = vec(&con.pos[3]);
            const float lift = 0.25f * math::length(b - a) + 0.2f;
            math::Vec3 prev = a;
            for (int k = 1; k <= 8; ++k) {
                const float u = static_cast<float>(k) / 8.0f;
                const math::Vec3 q = a + (b - a) * u + math::Vec3{0, lift * 4.0f * u * (1.0f - u), 0};
                out.push_back({prev, q, kLink});
                prev = q;
            }
            out.push_back({a, a + math::Vec3{0, 0.3f, 0}, kLink});
            if (con.flags & DT_OFFMESH_CON_BIDIR) out.push_back({b, b + math::Vec3{0, 0.3f, 0}, kLink});
        }
    }
    if (!include_paths || !im.crowd) return;
    for (const auto& [e, a] : im.agents) {
        if (a.idx < 0 || !a.has_destination || a.reached) continue;
        const dtCrowdAgent* ca = im.crowd->getAgent(a.idx);
        math::Vec3 prev = vec(ca->npos);
        for (int i = 0; i < ca->ncorners; ++i) {
            const math::Vec3 c = vec(&ca->cornerVerts[i * 3]);
            out.push_back({prev + math::Vec3{0, kLift * 2, 0}, c + math::Vec3{0, kLift * 2, 0}, kPath});
            prev = c;
        }
    }
}

// ---- registration and binding ---------------------------------------------------------------------

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<NavMeshSurfaceComponent>("NavMeshSurface", "Navigation")
            .field(&NavMeshSurfaceComponent::agent_radius, "agent_radius", {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "Clearance kept from walls (m)"})
            .field(&NavMeshSurfaceComponent::agent_height, "agent_height", {.min = 0.1f, .max = 20, .speed = 0.01f, .tooltip = "Minimum free height (m)"})
            .field(&NavMeshSurfaceComponent::max_climb, "max_climb", {.min = 0, .max = 5, .speed = 0.01f, .tooltip = "Highest step walked up or down (m)"})
            .field(&NavMeshSurfaceComponent::max_slope, "max_slope", {.min = 0, .max = 89, .speed = 0.5f, .hint = "degrees"})
            .field(&NavMeshSurfaceComponent::cell_size, "cell_size", {.min = 0.02f, .max = 2, .speed = 0.005f, .tooltip = "Voxel size: smaller is more accurate and slower to build"})
            .field(&NavMeshSurfaceComponent::cell_height, "cell_height", {.min = 0.02f, .max = 2, .speed = 0.005f})
            .field(&NavMeshSurfaceComponent::layer_mask, "layer_mask", {.tooltip = "Collider layers that contribute walkable geometry", .hint = "physics_layers"})
            .field(&NavMeshSurfaceComponent::auto_rebuild, "auto_rebuild", {.tooltip = "Rebuild when static colliders move or change"})
            .field(&NavMeshSurfaceComponent::tile_size, "tile_size", {.min = 0, .max = 1000, .speed = 0.5f, .label = "Tile Size",
                   .tooltip = "Metres per navmesh tile; 0 = automatic (one tile for small levels, tiles of 256 voxels above a million voxel columns). Tiled meshes rebuild only the tiles a change touches"})
            .field(&NavMeshSurfaceComponent::agent_type, "agent_type", {.tooltip = "Agent type this navmesh is for; empty = the default navmesh. NavAgents with this agent_type walk it"})
            .commit();
        scene::Schema<NavAgentComponent>("NavAgent", "Navigation")
            .field(&NavAgentComponent::speed, "speed", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "m/s"})
            .field(&NavAgentComponent::acceleration, "acceleration", {.min = 0, .max = 1000, .speed = 0.1f, .tooltip = "m/s^2"})
            .field(&NavAgentComponent::radius, "radius", {.min = 0.01f, .max = 10, .speed = 0.01f})
            .field(&NavAgentComponent::height, "height", {.min = 0.05f, .max = 20, .speed = 0.01f})
            .field(&NavAgentComponent::stopping_distance, "stopping_distance", {.min = 0, .max = 100, .speed = 0.01f})
            .field(&NavAgentComponent::base_offset, "base_offset", {.min = -100, .max = 100, .speed = 0.01f, .tooltip = "Entity origin height above the navmesh (agents without a CharacterController)"})
            .field(&NavAgentComponent::avoidance, "avoidance", {.tooltip = "Steer around other agents"})
            .field(&NavAgentComponent::rotate, "rotate", {.tooltip = "Turn to face the movement direction"})
            .field(&NavAgentComponent::turn_speed, "turn_speed", {.min = 0, .max = 5000, .speed = 1, .tooltip = "degrees per second"})
            .field(&NavAgentComponent::area_cost_scale, "area_cost_scale", {.min = 0, .max = 100, .speed = 0.01f,
                   .tooltip = "How much NavArea costs matter: 0 walks straight through, 1 as authored, 2 twice as picky"})
            .field(&NavAgentComponent::agent_type, "agent_type", {.tooltip = "Walk the NavMeshSurface with this agent_type; empty (or unknown) = the default navmesh"})
            .commit();
        scene::Schema<NavLinkComponent>("NavLink", "Navigation")
            .field(&NavLinkComponent::start, "start", {.speed = 0.01f, .tooltip = "Where agents step onto the link (local to the entity)"})
            .field(&NavLinkComponent::end, "end", {.speed = 0.01f, .tooltip = "Where they land (local to the entity)"})
            .field(&NavLinkComponent::radius, "radius", {.min = 0.05f, .max = 10, .speed = 0.01f, .tooltip = "How far from each end the navmesh may be (m)"})
            .field(&NavLinkComponent::bidirectional, "bidirectional", {.tooltip = "Off: agents only go from start to end, as for a drop"})
            .field(&NavLinkComponent::enabled, "enabled", {.tooltip = "Off: agents path as if the link were not there"})
            .field(&NavLinkComponent::cost, "cost", {.min = 1, .max = 1000, .speed = 0.05f,
                                                     .tooltip = "Crossing costs this many times its length; agents walk around when that is cheaper"})
            .field(&NavLinkComponent::arc_height, "arc_height", {.min = 0, .max = 100, .speed = 0.01f,
                                                                 .tooltip = "How high above the straight line agents rise mid-crossing (m); 0 for a ladder or a walk"})
            .field(&NavLinkComponent::duration, "duration", {.min = 0, .max = 60, .speed = 0.01f,
                                                             .tooltip = "Seconds to cross; 0 = its length at twice the agent's speed"})
            .field(&NavLinkComponent::tag, "tag", {.tooltip = "Reported to scripts and animation while crossing, e.g. jump or ladder"})
            .field(&NavLinkComponent::capacity, "capacity", {.min = 0, .max = 64,
                                                             .tooltip = "How many agents may cross at once; the rest wait at the start in turn. 0 = no limit"})
            .commit();
        scene::Schema<NavObstacleComponent>("NavObstacle", "Navigation")
            .field(&NavObstacleComponent::size, "size", {.min = 0, .max = 10000, .speed = 0.05f, .tooltip = "Box size (local to the entity, m)"})
            .field(&NavObstacleComponent::offset, "offset", {.speed = 0.01f, .tooltip = "Box centre relative to the entity (m)"})
            .field(&NavObstacleComponent::enabled, "enabled", {.tooltip = "Off: the navmesh ignores the obstacle"})
            .commit();
        scene::Schema<NavAreaComponent>("NavArea", "Navigation")
            .field(&NavAreaComponent::size, "size", {.min = 0, .max = 10000, .speed = 0.05f, .tooltip = "Box size (local to the entity, m)"})
            .field(&NavAreaComponent::offset, "offset", {.speed = 0.01f, .tooltip = "Box centre relative to the entity (m)"})
            .field(&NavAreaComponent::cost, "cost", {.min = 1, .max = 1000, .speed = 0.05f,
                   .tooltip = "Travel cost per metre inside the box, relative to plain ground (1). Agents walk a longer way round when it is cheaper; where boxes overlap the higher cost wins"})
            .field(&NavAreaComponent::walkable, "walkable", {.tooltip = "Off: cut the navmesh out inside the box (a no-go zone)"})
            .field(&NavAreaComponent::enabled, "enabled", {.tooltip = "Off: the navmesh ignores the box"})
            .commit();
        scene::Schema<NavArea2DComponent>("NavArea2D", "Navigation")
            .field(&NavArea2DComponent::size, "size", {.min = 0, .max = 100000, .speed = 0.05f, .tooltip = "Box size (local to the entity)"})
            .field(&NavArea2DComponent::offset, "offset", {.speed = 0.01f, .tooltip = "Box centre relative to the entity"})
            .field(&NavArea2DComponent::cost, "cost", {.min = 1, .max = 1000, .speed = 0.05f,
                   .tooltip = "Travel cost per unit inside the box, relative to plain ground (1); where boxes overlap the higher cost wins"})
            .field(&NavArea2DComponent::walkable, "walkable", {.tooltip = "Off: 2D agents never enter the box"})
            .field(&NavArea2DComponent::enabled, "enabled", {.tooltip = "Off: the grid ignores the box"})
            .commit();
        scene::Schema<NavGrid2DComponent>("NavGrid2D", "Navigation")
            .field(&NavGrid2DComponent::cell_size, "cell_size", {.min = 0.01f, .max = 10, .speed = 0.005f, .tooltip = "World units per grid cell (keep at or below agent_radius)"})
            .field(&NavGrid2DComponent::agent_radius, "agent_radius", {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "Clearance kept from obstacles"})
            .field(&NavGrid2DComponent::diagonal, "diagonal", {.tooltip = "Allow diagonal moves (never through a blocked corner)"})
            .field(&NavGrid2DComponent::layer_mask, "layer_mask", {.tooltip = "Collider layers that block", .hint = "physics_layers"})
            .field(&NavGrid2DComponent::bounds_min, "bounds_min", {.speed = 0.1f, .tooltip = "Area covered; leave min = max for the obstacles' bounds plus the margin"})
            .field(&NavGrid2DComponent::bounds_max, "bounds_max", {.speed = 0.1f})
            .field(&NavGrid2DComponent::margin, "margin", {.min = 0, .max = 1000, .speed = 0.1f, .tooltip = "Free space added around the obstacles (automatic bounds)"})
            .field(&NavGrid2DComponent::auto_rebuild, "auto_rebuild", {.tooltip = "Rebuild when static 2D colliders or tilemaps change"})
            .field(&NavGrid2DComponent::avoidance_horizon, "avoidance_horizon", {.min = 0.05f, .max = 30, .speed = 0.01f, .tooltip = "Seconds ahead that 2D agents avoid each other"})
            .field(&NavGrid2DComponent::avoidance_neighbor_distance, "avoidance_neighbor_distance", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Agents farther apart than this (centre to centre) ignore each other; 0 turns avoidance off"})
            .commit();
        scene::Schema<NavAgent2DComponent>("NavAgent2D", "Navigation")
            .field(&NavAgent2DComponent::speed, "speed", {.min = 0, .max = 1000, .speed = 0.05f, .tooltip = "Units per second"})
            .field(&NavAgent2DComponent::stopping_distance, "stopping_distance", {.min = 0, .max = 100, .speed = 0.01f})
            .field(&NavAgent2DComponent::rotate, "rotate", {.tooltip = "Turn (about Z) to face the movement direction"})
            .field(&NavAgent2DComponent::repath_interval, "repath_interval", {.min = 0, .max = 60, .speed = 0.01f, .tooltip = "Seconds between re-plans while walking (0 = only when the grid changes)"})
            .field(&NavAgent2DComponent::avoidance, "avoidance", {.tooltip = "Steer around other 2D agents"})
            .field(&NavAgent2DComponent::radius, "radius", {.min = 0, .max = 100, .speed = 0.01f, .tooltip = "Body radius used to keep apart from other agents"})
            .field(&NavAgent2DComponent::yield_when_arrived, "yield_when_arrived", {.tooltip = "After arriving, step aside for walking agents instead of blocking them"})
            .commit();
    });
}

namespace {
struct Binding {
    NavigationSystem* nav{nullptr};
};
} // namespace

void bind(Scene& scene, NavigationSystem* nav) {
    if (auto* b = scene.world().resource<Binding>()) b->nav = nav;
    else scene.world().set_resource<Binding>().nav = nav;
}

NavigationSystem* navigation_of(Scene& scene) {
    const auto* b = scene.world().resource<Binding>();
    return b ? b->nav : nullptr;
}

void add_navigation_systems(gameplay::Simulation& sim, NavigationSystem& nav) {
    register_components();
    NavigationSystem* n = &nav;
    sim.add_system("navigation.bind", gameplay::Phase::PreUpdate, [n](Scene& scene, const gameplay::FrameTime&) {
        if (navigation_of(scene) != n) bind(scene, n);
    });
    sim.add_system("navigation.update", gameplay::Phase::Update, [n](Scene& scene, const gameplay::FrameTime& t) {
        if (navigation_of(scene) != n) bind(scene, n);
        n->update(scene, t.dt);
    });
}

} // namespace gamut::navigation
