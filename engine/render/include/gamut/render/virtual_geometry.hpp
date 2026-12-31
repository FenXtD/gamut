// SPDX-License-Identifier: Apache-2.0
// Virtualised geometry (ADR-0700): a mesh split into small clusters of triangles that form a
// hierarchy of detail levels (a DAG, not a tree), and the per-view selection of the clusters to
// draw so that every part of the surface is drawn at the coarsest level whose geometric error
// projects below a pixel budget.
//
// Build: level 0 is the mesh cut into meshlets. Each further level groups neighbouring clusters,
// merges each group, simplifies it to about half its triangles while locking the group's border
// vertices, and splits the result into new clusters. Because borders are locked, a group can be
// swapped for its simplified version without cracks against neighbours of any level.
//
// Selection (the "cut"): a cluster is drawn when its own error projects at or below the budget and
// its parent group's error projects above it. Errors and their bounding spheres are made monotonic
// during the build (a parent's error is never smaller and its sphere always contains the children's),
// so the test gives exactly one cluster layer for every point of the surface.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/render/mesh.hpp"

#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace gamut::render {

inline constexpr std::uint32_t kVirtualGeometryVersion = 1;

// Error value of clusters that have no coarser replacement (the roots of the DAG).
inline constexpr float kVirtualRootError = std::numeric_limits<float>::max();

struct VirtualCluster {
    std::uint32_t first_index{0}; // into VirtualGeometry::indices (triangle list, mesh vertex ids)
    std::uint32_t index_count{0};
    math::Vec4 bounds;        // xyz centre, w radius of the cluster's own triangles (culling)
    math::Vec4 lod_bounds;    // sphere the cluster's own error is measured from
    float error{0.0f};        // geometric error in mesh units (0 at level 0)
    math::Vec4 parent_bounds; // sphere of the group that replaces this cluster
    float parent_error{kVirtualRootError};
    math::Vec3 cone_apex;     // backface cone: every triangle faces away when
    math::Vec3 cone_axis;     // dot(normalize(apex - eye), axis) >= cutoff
    float cone_cutoff{1.0f};  // 1 = no culling possible
    std::uint32_t group{0};   // group this cluster belongs to (same parent for all its members)
    std::uint8_t level{0};
    [[nodiscard]] std::uint32_t triangle_count() const noexcept { return index_count / 3; }
    [[nodiscard]] bool root() const noexcept { return parent_error == kVirtualRootError; }
};

// Node of the cluster culling hierarchy (ADR-1650): a bounding-volume tree per detail level over
// the clusters of that level, so a cut skips whole branches whose clusters are all too coarse, all
// replaced by their parent or all outside the frustum instead of testing every cluster. Derived
// from the clusters at build and load time; not serialized.
struct VirtualClusterNode {
    math::Vec4 bounds;        // contains every cluster's `bounds` below (frustum culling)
    math::Vec4 lod_bounds;    // contains every cluster's `lod_bounds` below
    math::Vec4 parent_bounds; // contains every non-root cluster's `parent_bounds` below
    float min_error{0.0f};    // smallest `error` below
    float max_parent_error{0.0f}; // largest `parent_error` below (kVirtualRootError if any root)
    std::uint32_t first{0};   // leaf: first entry in VirtualGeometry::node_clusters; inner: first child node
    std::uint32_t count{0};   // leaf: cluster count; inner: 0
    std::uint32_t second{0};  // inner: second child node
    [[nodiscard]] bool leaf() const noexcept { return count != 0; }
};

struct VirtualGeometry {
    std::vector<std::uint32_t> indices; // every cluster's triangles, cluster after cluster
    std::vector<VirtualCluster> clusters;
    // Culling hierarchy (ADR-1650), rebuilt by build_cluster_hierarchy; empty = linear scan.
    std::vector<VirtualClusterNode> nodes;
    std::vector<std::uint32_t> node_clusters; // cluster ids in leaf order
    std::vector<std::uint32_t> node_roots;    // one tree root per level that has clusters
    std::uint32_t vertex_count{0};      // vertices of the source mesh the indices refer to
    std::uint32_t level_count{0};
    std::uint32_t group_count{0};
    math::Aabb bounds;
    std::size_t folds_removed{0}; // build diagnostic (ADR-0710): folded simplifier triangles dropped; not serialized
    [[nodiscard]] bool empty() const noexcept { return clusters.empty(); }
    [[nodiscard]] std::size_t triangle_count(std::uint32_t level) const noexcept;
    [[nodiscard]] std::size_t root_triangle_count() const noexcept;
    [[nodiscard]] std::size_t memory_bytes() const noexcept {
        return indices.size() * sizeof(std::uint32_t) + clusters.size() * sizeof(VirtualCluster) +
               nodes.size() * sizeof(VirtualClusterNode) + (node_clusters.size() + node_roots.size()) * sizeof(std::uint32_t);
    }
};

struct VirtualGeometrySettings {
    std::uint32_t max_vertices{64};    // per cluster (meshlet limits that fit mesh-shader hardware)
    std::uint32_t max_triangles{124};  // per cluster; at most 255
    std::uint32_t group_size{8};       // clusters merged and simplified together
    float reduction{0.5f};             // triangle target of a simplified group relative to the group
    float min_reduction{0.85f};        // a group that keeps more than this fraction stops (a root)
    std::uint32_t max_levels{24};
    float normal_weight{0.5f};         // attribute weight of normals in the simplifier (0 = positions only)
    float uv_weight{0.0f};             // attribute weight of uv (keeps texture seams tighter)
};

// Builds the hierarchy for `mesh` (LOD 0 indices; skinned, morphing meshes are refused: their
// errors move with the pose). Deterministic for the same input and settings.
[[nodiscard]] Result<VirtualGeometry> build_virtual_geometry(const MeshData& mesh,
                                                             const VirtualGeometrySettings& settings = {});

// Builds and attaches `mesh.virtual_geometry` when the mesh is eligible: static (not skinned, no
// morph targets) and at least `min_triangles` triangles. Returns whether it was attached; a mesh
// the builder refuses keeps rendering through its LODs. Call after optimize_mesh (which drops it).
bool attach_virtual_geometry(MeshData& mesh, std::size_t min_triangles = 0, const VirtualGeometrySettings& settings = {});

// (Re)builds the culling hierarchy from `vg.clusters` (ADR-1650). build_virtual_geometry and
// deserialize_virtual_geometry call it; call it again after editing clusters by hand. Deterministic.
void build_cluster_hierarchy(VirtualGeometry& vg);

// Internal consistency of a built or loaded hierarchy (ranges, monotonic errors and spheres,
// matching parents inside each group). Empty string when valid.
[[nodiscard]] std::string validate_virtual_geometry(const VirtualGeometry& vg);

struct ClusterView {
    math::Mat4 model;                 // object to world
    math::Vec3 eye;                   // camera position in world space
    float pixels_per_unit{1000.0f};   // viewport height / (2 tan(fov_y / 2)) for perspective
    float error_pixels{1.0f};         // budget: largest projected error allowed, in pixels
    bool orthographic{false};         // pixels_per_unit is then pixels per world unit, no distance term
    const math::Frustum* frustum{nullptr}; // world-space planes; null = no frustum culling
    bool backface_culling{false};     // reject clusters whose triangles all face away (perspective)
    bool linear{false};               // test every cluster instead of walking the hierarchy (reference path)
};

struct ClusterSelectionStats {
    std::size_t tested{0};
    std::size_t selected{0};
    std::size_t triangles{0};
    std::size_t frustum_culled{0};
    std::size_t backface_culled{0};
    std::size_t nodes_visited{0};     // hierarchy nodes tested (ADR-1650); 0 on the linear path
};

// Appends the ids of the clusters to draw for `view` to `out` (in cluster order). Walks the culling
// hierarchy when it is current and gives exactly the clusters the linear scan gives; `tested` then
// counts only the clusters in leaves that were reached.
void select_clusters(const VirtualGeometry& vg, const ClusterView& view, std::vector<std::uint32_t>& out,
                     ClusterSelectionStats* stats = nullptr);

// A contiguous range of the index buffer: neighbouring selected clusters stored back to back merge
// into one range, so a cut draws with far fewer calls than clusters.
struct ClusterRun {
    std::uint32_t first_index{0}, index_count{0};
};

// Converts a selection (ascending cluster ids, as select_clusters returns) into merged index ranges,
// offset by `index_base` (where VirtualGeometry::indices start in the GPU index buffer). Returns the
// triangle count.
std::size_t cluster_runs(const VirtualGeometry& vg, std::span<const std::uint32_t> selection, std::uint32_t index_base,
                         std::vector<ClusterRun>& out);

// Copies the triangles of `selection` into one index list (for drawing on the CPU path or tests).
void gather_cluster_indices(const VirtualGeometry& vg, std::span<const std::uint32_t> selection,
                            std::vector<std::uint32_t>& out);

// Binary form (little-endian, versioned) used by the cooked mesh cache.
[[nodiscard]] std::vector<std::uint8_t> serialize_virtual_geometry(const VirtualGeometry& vg);
[[nodiscard]] Result<VirtualGeometry> deserialize_virtual_geometry(std::span<const std::uint8_t> bytes);

} // namespace gamut::render
