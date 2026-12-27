// SPDX-License-Identifier: Apache-2.0
// GNM Head (ADR-1138): Google's scan-learned parametric head, baked into an engine-native asset.
//
// One embedded asset (engine/anatomy/data/gnm_head.bin, baked by tools/anatomy/bake_gnm_head.py)
// holds the OpenXR variant of GNM Head v4.0 (https://github.com/google/GNM, Apache-2.0): a single
// 17,821-vertex topology (18,437 render vertices after the UV-seam split) with skin, both eyeballs,
// upper and lower teeth with gums, and a tongue; 126 identity components (113 head, 10 teeth,
// 3 eyes), 68 FACS-named expression shapes and a 4-joint skinning rig (Neck, Head, Eye.L, Eye.R).
//
// The model is purely linear, as in GNM's own forward pass:
//   rest     = template + identity_basis * identity + expression_basis * expression
//   joints   = template_joints + joint_identity_basis * identity
//   posed    = linear blend skinning of `rest` over the joints (axis-angle, world-aligned)
// Units are metres, +Y up, the face looks along +Z and +X is the head's left, as elsewhere in
// Gamut. No GNM code runs in Gamut; GNM data is read only by the offline bake.
//
// GNM Head is a separate model from MIMIC Human (ADR-0610): it has its own topology and no body,
// so it is not an anatomy::Body. Its expression names match MHR's FACS shapes, so
// arkit_expressions() builds the same 52 ARKit shapes the engine's face layers drive
// (mimic::arkit_recipe), and write_glb() exports them as morph targets on a skinned head.
#pragma once
#include "gamut/anatomy/anatomy.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::anatomy::gnm {

inline constexpr std::size_t kIdentityCount = 126;  // head_000..112, teeth_000..009, eyes_000..002
inline constexpr std::size_t kExpressionCount = 68; // FACS action units, snake_case ("jaw_drop")
inline constexpr std::size_t kJointCount = 4;       // Neck, Head, Eye.L, Eye.R

struct Info {
    std::uint32_t source_vertices{0}; // GNM's own vertices (the bases are indexed by these)
    std::uint32_t vertices{0};        // render vertices (split at UV seams)
    std::uint32_t triangles{0};
    std::size_t identity{0}, expressions{0}, joints{0};
};
// Throws std::runtime_error if the embedded asset is malformed.
[[nodiscard]] const Info& info();
[[nodiscard]] std::span<const std::string> identity_names();
[[nodiscard]] std::span<const std::string> expression_names(); // GNM's FACS names
[[nodiscard]] std::span<const std::string> joint_names();
[[nodiscard]] std::span<const int> joint_parents();
// Index into expression_names() or identity_names(), -1 when absent.
[[nodiscard]] int expression_index(std::string_view facs_name) noexcept;
[[nodiscard]] int identity_index(std::string_view name) noexcept;
// The GNM expression for one of MIMIC's FACS names (mimic::facs_names(), MHR's camelCase such as
// "lipCornerPuller_L"), -1 when GNM has none (tongueWide). MHR's four lipsToward_* quadrants all
// map to GNM's single lips_toward (ADR-1362).
[[nodiscard]] int facs_index(std::string_view mhr_facs_name) noexcept;
// For each render vertex, the GNM source vertex it was split from.
[[nodiscard]] std::span<const std::uint32_t> render_to_source();

// Inputs of GNM's forward pass. Missing trailing entries are 0; extra entries are ignored.
// Identity coefficients are in standard deviations (about -3 .. 3 covers the population);
// expression weights are 0 .. 1; rotation[j] is joint j's axis-angle turn in world axes
// (radians), translation moves the root (Neck) joint.
struct Params {
    std::vector<float> identity;
    std::vector<float> expression;
    std::array<math::Vec3, kJointCount> rotation{};
    math::Vec3 translation{};
};

// A material range of Head::indices: "skin", "left_eye", "right_eye", "upper_teeth_and_gums",
// "lower_teeth_and_gums", "tongue".
struct Component {
    std::string name;
    std::uint32_t first_index{0}, index_count{0};
};

struct Head {
    std::vector<math::Vec3> positions, normals; // render vertices
    std::vector<std::array<float, 2>> uvs;     // GNM's UV layout (0..1), v = 0 at the top as in glTF
    std::vector<std::uint32_t> indices;         // triangles, counter-clockwise from outside
    std::vector<Component> components;
    std::array<math::Vec3, kJointCount> joints{}; // rest joint positions for this identity
    std::vector<std::array<float, kJointCount>> skin_weights; // per render vertex, sum 1
    Params params;                                             // what it was made from
};

// The GNM source vertices for `params` (17,821 positions), exactly GNM's forward pass up to the
// 8/16-bit quantisation of the bases (identity shapes within 0.04 mm per unit coefficient).
[[nodiscard]] std::vector<math::Vec3> evaluate(const Params& params);
// The rest joint positions (Neck, Head, Eye.L, Eye.R) for `identity` alone (no expression or pose),
// as Head::joints; cheaper than generate() when only the rig is wanted (ADR-1361).
[[nodiscard]] std::array<math::Vec3, kJointCount> rest_joints(std::span<const float> identity);
// A renderable head: evaluate() split onto render vertices, with normals, UVs and components.
[[nodiscard]] Head generate(const Params& params = {});

// GNM expression weights for ARKit blend-shape weights (names as in anatomy::expression_names(),
// e.g. from a face-tracking stream), through mimic::arkit_recipe. Unknown names are ignored.
// GNM has a single `lips_toward` shape where MHR has four, so mouthClose drives it once; the
// eye-look shapes move the lids only, because GNM turns the eyeballs with the eye joints.
[[nodiscard]] std::vector<float> expression_from_arkit(std::span<const std::string_view> names,
                                                       std::span<const float> weights);

// The 52 ARKit shapes (anatomy::expression_names() order) as sparse render-vertex offsets at full
// weight, built on `head`'s identity at rest. The eye-look shapes also turn the eyeball about its
// eye joint (up 22, down 25, in and out 28 degrees, as MIMIC's, ADR-0617).
[[nodiscard]] std::vector<Expression> arkit_expressions(const Head& head);

// glTF 2.0 binary: one skinned mesh with a primitive per component sharing the vertex data, the
// 4-joint skeleton named as in joint_names(), and `shapes` as sparse morph targets (targetNames
// in mesh.extras). Pass arkit_expressions(head) for a head the engine's face layers can drive.
[[nodiscard]] std::vector<std::uint8_t> write_glb(const Head& head, std::span<const Expression> shapes = {},
                                                  std::string_view name = "GNM Head");

// Self-checks: finite data, index bounds, weight sums, component coverage.
[[nodiscard]] std::vector<std::string> validate(const Head& head);

} // namespace gamut::anatomy::gnm
