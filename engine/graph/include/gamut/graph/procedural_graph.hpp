// SPDX-License-Identifier: Apache-2.0
// Procedural content graphs (ADR-2501).
//
// A `.vpcg` asset is a node graph (the visual script document model with
// "domain": "procedural") that places things in a world: source nodes make point sets (a grid, a
// random scatter, a Poisson-disc fill), point nodes project them onto a surface, filter them by
// height, slope, noise, chance, a box or distance to other points, thin them so no two are closer
// than a radius, jitter their yaw and scale and tag them with an asset, and one Output node
// collects the points to spawn. It is the Unreal PCG / Houdini scatter idea in the engine's own
// graph editor, evaluated on the CPU rather than compiled to Luau or GLSL.
//
// - Only Points pins are linked; every other input is a literal on the node.
// - Evaluation is deterministic: each point carries a seed made from the graph seed, the node that
//   created it and its index, and every random choice hashes that seed with the deciding node's
//   id, so a point kept by a filter keeps the same yaw, scale and fate downstream, and changing
//   one branch of a graph does not reshuffle the others.
// - The surface (usually a terrain) comes from the caller through `ProceduralContext::surface`;
//   with none, Project keeps each point's height and gives it an up normal.
// - Splines (ADR-2505) come from the caller too, by name, through `ProceduralContext::splines`:
//   Spline Points places points along one, Spline Distance keeps points near or away from one
//   (a road corridor) and Inside Spline keeps the points within a closed one (a forest outline).
// - Attributes (ADR-2510): Set Attribute gives points named numbers (up to
//   kMaxPointAttributes per graph) from a constant, a random range or the point's density,
//   height or slope; Attribute Filter splits by one and Use Attribute remaps one onto the
//   point's density, scale or yaw; Attribute Math (ADR-2519) combines two attributes or one and
//   a constant into another. They reach the Output in ProceduralPoint::attributes, named by
//   ProceduralResult::attributes.
// - Meshes (ADR-2519) come from the caller by name through `ProceduralContext::meshes`: Mesh
//   Surface scatters points over a named entity's triangles, weighted by area, with the face
//   normal as each point's normal.
// - Volumes (ADR-2681) come from the caller by name through `ProceduralContext::volumes`: Volume
//   Sampler fills a named box or sphere with a world-aligned 3D lattice of points, and Inside
//   Volume keeps the points within one (a clearing, a cave, a floating island's bounds).
// - Point sets are limited to kMaxProceduralPoints per node; a node that would make more is an
//   error rather than an allocation failure.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/graph/graph.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::graph {

inline constexpr std::string_view kProceduralGraphExtension = ".vpcg";
inline constexpr std::string_view kProceduralOutputNode = "pcg.output";
inline constexpr std::size_t kMaxProceduralPoints = 1'000'000;
inline constexpr std::size_t kMaxPointAttributes = 8; // named per graph (ADR-2510, ADR-2519)

// Every procedural node type, in palette order.
[[nodiscard]] std::span<const NodeDesc> procedural_node_library();

struct ProceduralPoint {
    math::Vec3 position;
    math::Vec3 normal{0.0f, 1.0f, 0.0f}; // surface normal after Project (up before)
    math::Vec3 up{0.0f, 1.0f, 0.0f};     // what the spawned object's +Y points along
    float yaw{0.0f};                     // radians about `up`
    float scale{1.0f};
    float density{1.0f};     // 0..1; Noise writes its value here
    std::uint32_t seed{0};   // stable per point (see the header comment)
    std::uint32_t asset{0};  // index into ProceduralResult::assets; 0 = none
    // Values of the graph's attributes (ProceduralResult::attributes names them, in order); an
    // attribute no Set Attribute wrote on this point's way is 0 (ADR-2510).
    std::array<float, kMaxPointAttributes> attributes{};
};

struct ProceduralResult {
    std::vector<ProceduralPoint> points; // what reached the Output node, in a stable order
    std::vector<std::string> assets{std::string()}; // assets[0] is "" (no asset)
    std::vector<std::string> attributes;            // names of ProceduralPoint::attributes
    // The attribute's value on `p`, or nothing when the graph has no attribute of that name.
    [[nodiscard]] std::optional<float> attribute(const ProceduralPoint& p, std::string_view name) const noexcept;
    std::vector<GraphDiagnostic> diagnostics;
    [[nodiscard]] bool ok() const noexcept;
    // "node 12 (Grid): message" lines for every error.
    [[nodiscard]] std::string error_text() const;
    [[nodiscard]] std::string_view asset_of(const ProceduralPoint& p) const noexcept;
};

inline constexpr std::size_t kProceduralSurfaceLayers = 16; // a terrain's paint layers
struct SurfaceHit {
    float height{0.0f};
    math::Vec3 normal{0.0f, 1.0f, 0.0f};
    // Paint-layer weights at (x, z) as fractions of all layers, for Set Attribute's layer source
    // (ADR-2705); samplers without paint leave has_layers false and the weights read as 0.
    std::array<float, kProceduralSurfaceLayers> layers{};
    bool has_layers{false};
};
// The surface under (x, z), or false where there is none (off a terrain, in a hole).
using SurfaceSampler = std::function<bool(float x, float z, SurfaceHit& hit)>;

// A spline as a world-space polyline (dense enough that straight segments follow the curve).
struct ProceduralSpline {
    std::vector<math::Vec3> points;
    bool closed{false}; // the last point joins the first
};
// Finds the spline called `name`; false when there is none.
using SplineLookup = std::function<bool(std::string_view name, ProceduralSpline& out)>;

// A triangle mesh in world space (ADR-2519): a triangle list over `positions`.
struct ProceduralMesh {
    std::vector<math::Vec3> positions;
    std::vector<std::uint32_t> indices;
};
// Finds the mesh of the entity called `name`; false when there is none.
using MeshLookup = std::function<bool(std::string_view name, ProceduralMesh& out)>;

// A volume (ADR-2681): the unit cube centred on the origin (-0.5 to 0.5 on each axis), or the
// sphere inscribed in it, moved into world space by `to_world` (which may rotate, scale unevenly
// and shear it into any parallelepiped or ellipsoid).
struct ProceduralVolume {
    math::Mat4 to_world{};
    bool sphere{false};
};
// Finds the volume called `name`; false when there is none.
using VolumeLookup = std::function<bool(std::string_view name, ProceduralVolume& out)>;

struct ProceduralContext {
    std::uint32_t seed{0};
    SurfaceSampler surface;
    SplineLookup splines;
    MeshLookup meshes;
    VolumeLookup volumes; // ADR-2681
};

// True when the graph has a node that reads a spline (a caller can skip rebuilding other graphs
// when splines change).
[[nodiscard]] bool procedural_graph_uses_splines(const ScriptGraph& graph);
// True when the graph has a node that reads a scene mesh (Mesh Surface).
[[nodiscard]] bool procedural_graph_uses_meshes(const ScriptGraph& graph);
// The spline and mesh entity names the graph's nodes read, sorted and without repeats (empty
// names are left out), so a caller rebuilds a graph only when one of those entities changes
// (ADR-2680).
[[nodiscard]] std::vector<std::string> procedural_graph_spline_names(const ScriptGraph& graph);
[[nodiscard]] std::vector<std::string> procedural_graph_mesh_names(const ScriptGraph& graph);
// The volume entity names the graph's Volume Sampler and Inside Volume nodes read (ADR-2681).
[[nodiscard]] std::vector<std::string> procedural_graph_volume_names(const ScriptGraph& graph);

[[nodiscard]] ProceduralResult evaluate_procedural_graph(const ScriptGraph& graph, const ProceduralContext& context = {});
// The errors and warnings evaluation would report, without making any points.
[[nodiscard]] std::vector<GraphDiagnostic> validate_procedural_graph(const ScriptGraph& graph);

// The graph a new procedural graph begins with: a Poisson-disc fill projected onto the surface,
// kept off steep slopes, with random yaw and scale.
[[nodiscard]] ScriptGraph starter_procedural_graph();

// 2D value noise in [0, 1] (smoothstep-interpolated lattice hashes), the one Noise uses.
[[nodiscard]] float procedural_noise(float x, float z, std::uint32_t seed) noexcept;

} // namespace gamut::graph
