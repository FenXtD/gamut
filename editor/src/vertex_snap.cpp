// Vertex snapping for the Move gizmo (Unreal's V): the dragged pivot jumps to the nearest mesh
// vertex of another object under the pointer, or failing that an edge midpoint (ADR-1542).

#include "gamut/editor/editor.hpp"

#include "gamut/assets/database.hpp"
#include "gamut/runtime/scene_lightmap.hpp"
#include "gamut/runtime/scene_view.hpp"
#include "gamut/scene/scene.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace gamut::editor {

using namespace scene;

namespace {

// At most this many vertices are kept per mesh; denser meshes keep an even subset (every n-th
// unique position), which still lands on corners and edges well enough to align props.
constexpr std::size_t kMaxSnapVertices = 65536;

// Positions with duplicates (to 1e-4 units) removed, thinned evenly to kMaxSnapVertices.
template <class Position>
std::vector<math::Vec3> unique_points(std::size_t count, Position&& position) {
    struct Key {
        std::int32_t x, y, z;
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const noexcept {
            return static_cast<std::size_t>(k.x) * 73856093u ^ static_cast<std::size_t>(k.y) * 19349663u ^ static_cast<std::size_t>(k.z) * 83492791u;
        }
    };
    std::unordered_set<Key, KeyHash> seen;
    std::vector<math::Vec3> out;
    seen.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const math::Vec3 v = position(i);
        const Key k{static_cast<std::int32_t>(std::lround(v.x * 1e4f)), static_cast<std::int32_t>(std::lround(v.y * 1e4f)),
                    static_cast<std::int32_t>(std::lround(v.z * 1e4f))};
        if (seen.insert(k).second) out.push_back(v);
    }
    if (out.size() > kMaxSnapVertices) {
        const std::size_t step = (out.size() + kMaxSnapVertices - 1) / kMaxSnapVertices;
        std::size_t w = 0;
        for (std::size_t i = 0; i < out.size(); i += step) out[w++] = out[i];
        out.resize(w);
    }
    return out;
}

// Corners, the midpoints of triangle edges (ADR-1542) and the centres of flat faces (ADR-1578):
// a cube offers its edge middles and face centres, a cylinder its cap centres.
Editor::SnapPoints snap_points(const render::MeshData& m) {
    Editor::SnapPoints out;
    out.vertices = unique_points(m.vertices.size(), [&](std::size_t i) { return m.vertices[i].position; });
    std::vector<math::Vec3> mids;
    mids.reserve(m.indices.size());
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3)
        for (std::size_t c = 0; c < 3; ++c) {
            const std::uint32_t a = m.indices[t + c], b = m.indices[t + (c + 1) % 3];
            if (a < m.vertices.size() && b < m.vertices.size()) mids.push_back((m.vertices[a].position + m.vertices[b].position) * 0.5f);
        }
    // Face centres (ADR-1578): triangles, and polygons such as a cylinder's caps.
    std::vector<math::Vec3> positions;
    positions.reserve(m.vertices.size());
    for (const auto& v : m.vertices) positions.push_back(v.position);
    for (const math::Vec3& c : gizmo::face_centres(positions, m.indices)) mids.push_back(c);
    out.midpoints = unique_points(mids.size(), [&](std::size_t i) { return mids[i]; });
    // Unique edges (either direction), thinned like the points (ADR-1579).
    struct EdgeKey {
        std::int32_t a[3], b[3];
        bool operator==(const EdgeKey& o) const noexcept {
            return std::equal(a, a + 3, o.a) && std::equal(b, b + 3, o.b);
        }
    };
    struct EdgeHash {
        std::size_t operator()(const EdgeKey& k) const noexcept {
            std::size_t h = 1469598103u;
            for (int i = 0; i < 3; ++i) h = (h ^ static_cast<std::size_t>(k.a[i])) * 1099511628211u ^ static_cast<std::size_t>(k.b[i]) * 2654435761u;
            return h;
        }
    };
    auto quant = [](math::Vec3 v, std::int32_t (&q)[3]) {
        q[0] = static_cast<std::int32_t>(std::lround(v.x * 1e4f));
        q[1] = static_cast<std::int32_t>(std::lround(v.y * 1e4f));
        q[2] = static_cast<std::int32_t>(std::lround(v.z * 1e4f));
    };
    std::unordered_set<EdgeKey, EdgeHash> seen_edges;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3)
        for (std::size_t c = 0; c < 3; ++c) {
            const std::uint32_t ia = m.indices[t + c], ib = m.indices[t + (c + 1) % 3];
            if (ia >= m.vertices.size() || ib >= m.vertices.size()) continue;
            math::Vec3 pa = m.vertices[ia].position, pb = m.vertices[ib].position;
            EdgeKey k{};
            quant(pa, k.a);
            quant(pb, k.b);
            if (std::lexicographical_compare(k.b, k.b + 3, k.a, k.a + 3)) {
                std::swap(k.a, k.b);
                std::swap(pa, pb);
            }
            if (std::equal(k.a, k.a + 3, k.b)) continue;
            if (seen_edges.insert(k).second) out.edges.push_back({pa, pb});
        }
    if (out.edges.size() > kMaxSnapVertices) {
        const std::size_t step = (out.edges.size() + kMaxSnapVertices - 1) / kMaxSnapVertices;
        std::size_t w = 0;
        for (std::size_t i = 0; i < out.edges.size(); i += step) out.edges[w++] = out.edges[i];
        out.edges.resize(w);
    }
    return out;
}

} // namespace

const Editor::SnapPoints& Editor::snap_vertices(Entity e) {
    static const SnapPoints kNone;
    const auto* mr = active_scene().world().get<MeshRendererComponent>(e);
    if (!mr) return kNone;
    const std::string key = mr->mesh_asset.is_nil() ? "prim:" + mr->primitive : mr->mesh_asset.to_string() + "#" + std::to_string(mr->mesh_index);
    if (const auto it = snap_vertices_.find(key); it != snap_vertices_.end()) return it->second;
    SnapPoints verts;
    if (mr->mesh_asset.is_nil()) {
        verts = snap_points(runtime::primitive_mesh_data(mr->primitive));
    } else if (db_) {
        // Geometry only (no textures); the GPU cache drops its CPU copy after upload.
        if (auto m = db_->load_model_geometry(mr->mesh_asset); m && mr->mesh_index < m->meshes.size())
            verts = snap_points(m->meshes[mr->mesh_index].data);
    }
    return snap_vertices_.emplace(key, std::move(verts)).first->second;
}

std::optional<math::Vec3> Editor::vertex_snap_target(math::Vec2 pixel, math::Vec2 size, float radius) {
    Scene& s = active_scene();
    if (runtime::scene_view_mode(s) == runtime::ViewMode::TwoD) return std::nullopt;
    const gizmo::View view = gizmo_view(size);
    std::unordered_set<std::uint64_t> moving;
    for (const GizmoTarget& t : gizmo_targets_)
        if (const Entity e = s.find(t.id); !e.is_null()) moving.insert(e.bits());
    if (gizmo_targets_.empty())
        for (const Uuid& id : selection())
            if (const Entity e = s.find(id); !e.is_null()) moving.insert(e.bits());
    // Children of a moving object move with it: never snap to them.
    auto moves = [&](Entity e) {
        for (Entity p = e; !p.is_null(); p = s.parent(p))
            if (moving.contains(p.bits())) return true;
        return false;
    };

    // Corners first; edge midpoints and face centres (ADR-1542, ADR-1578) only when no corner is
    // in reach, and points along edges (ADR-1579) only when neither is, so V still lands on the
    // corner a user aims at.
    std::optional<math::Vec3> best;
    const render::Camera3D cam = camera_.camera3d();
    // Tier 0: corners; 1: edge midpoints and face centres; 2: any point along an edge (ADR-1579).
    for (const int tier : {0, 1, 2}) {
        float best_d2 = radius * radius, best_depth = std::numeric_limits<float>::max();
        s.world().each<MeshRendererComponent, WorldTransform>([&](Entity e, const MeshRendererComponent& mr, const WorldTransform& wt) {
            if (!mr.visible || moves(e) || is_editor_unpickable(e) || is_editor_hidden(e)) return;
            // Cheap reject: the pointer must be near the projected bounds.
            bool has_mesh = false;
            const math::Aabb local = entity_bounds(e, &has_mesh);
            if (!has_mesh) return;
            math::Vec2 lo{std::numeric_limits<float>::max(), std::numeric_limits<float>::max()}, hi{-lo.x, -lo.y};
            bool any_front = false, any_behind = false;
            for (int i = 0; i < 8; ++i) {
                const math::Vec3 c{(i & 1) ? local.max.x : local.min.x, (i & 2) ? local.max.y : local.min.y, (i & 4) ? local.max.z : local.min.z};
                if (const auto p = view.project(wt.matrix.transform_point(c))) {
                    any_front = true;
                    lo = {std::min(lo.x, p->x), std::min(lo.y, p->y)};
                    hi = {std::max(hi.x, p->x), std::max(hi.y, p->y)};
                } else {
                    any_behind = true;
                }
            }
            if (!any_front) return;
            if (!any_behind && (pixel.x < lo.x - radius || pixel.x > hi.x + radius || pixel.y < lo.y - radius || pixel.y > hi.y + radius)) return;
            const SnapPoints& points = snap_vertices(e);
            auto consider = [&](math::Vec3 w) {
                const auto p = view.project(w);
                if (!p) return;
                const float dx = p->x - pixel.x, dy = p->y - pixel.y, d2 = dx * dx + dy * dy;
                if (d2 > best_d2 + 1.0f) return;
                const float depth = math::length(w - cam.position);
                // Within a pixel of the best so far, the nearer point wins (front corners over back ones).
                if (d2 < best_d2 - 1.0f || depth < best_depth) {
                    best = w;
                    best_d2 = std::min(d2, best_d2);
                    best_depth = depth;
                }
            };
            if (tier < 2) {
                for (const math::Vec3& v : tier == 1 ? points.midpoints : points.vertices) consider(wt.matrix.transform_point(v));
            } else {
                for (const auto& edge : points.edges)
                    if (const auto w = gizmo::nearest_on_segment(view, wt.matrix.transform_point(edge[0]), wt.matrix.transform_point(edge[1]), pixel))
                        consider(*w);
            }
        });
        if (best) break;
    }
    return best;
}

} // namespace gamut::editor
