// SPDX-License-Identifier: Apache-2.0
// GNM Head (ADR-1138): Google's scan-learned parametric head, baked into an engine-native asset.
//
// One embedded asset (engine/anatomy/data/gnm_head.bin, baked by tools/anatomy/bake_gnm_head.py)
// holds GNM Head v4.0 (https://github.com/google/GNM, Apache-2.0): a single 17,821-vertex topology
// (18,437 render vertices after the UV-seam split) with skin, both eyeballs, upper and lower teeth
// with gums, and a tongue; the full HEAD variant's 253 identity components (ADR-2630: 170 head,
// 3 eyes, 80 teeth), the OpenXR variant's 68 FACS-named expression shapes and a 4-joint skinning
// rig (Neck, Head, Eye.L, Eye.R). The two upstream variants share topology, template, rig and the
// first 113 head, 3 eye and 10 teeth identity components bit for bit, so identity_names() lists
// the OpenXR variant's 126 first (indices unchanged since ADR-1138) and then the HEAD variant's
// other 127 (head_113..169, teeth_010..079). GNM's 383 PCA expressions (what GNM Prediction and
// the semantic sampler produce) are converted to the 68 FACS shapes (facs_from_pca).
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

// head_000..112, eyes_000..002, teeth_000..009 (the OpenXR variant, in its order), then
// head_113..169 and teeth_010..079 (ADR-2630).
inline constexpr std::size_t kIdentityCount = 253;
inline constexpr std::size_t kOpenXrIdentityCount = 126; // the OpenXR variant's identity prefix
inline constexpr std::size_t kHeadComponentCount = 170;  // head_000..169 (skull and face skin)
inline constexpr std::size_t kPcaExpressionCount = 383;  // GNM HEAD's localised PCA expressions
inline constexpr std::size_t kLandmarkCount = 68;        // GNM head_sparse_68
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

// ---- Full identity space (ADR-2630) ---------------------------------------------------------

// For each identity_names() entry, its index in GNM's HEAD variant (GNM's own 253-vector order:
// head_000..169, eyes_000..002, teeth_000..079).
[[nodiscard]] std::span<const std::uint32_t> head_variant_index();
// A 253-coefficient identity in GNM HEAD order (GMR, the fitter, the semantic sampler) in
// identity_names() order, and back. Exact permutations; missing entries are 0.
[[nodiscard]] std::vector<float> identity_from_head_variant(std::span<const float> head_order);
[[nodiscard]] std::vector<float> identity_to_head_variant(std::span<const float> identity);

// Mirror (x -> -x). GNM's PCA identity space is not closed under mirroring, so the mirror of an
// identity is the least-squares best identity for the mirrored shape (a baked 253 x 253 operator);
// mirror_identity_residual() reports how far the mirrored shape is from it (metres RMS over the
// source vertices). symmetrize_identity() is the average of an identity and its mirror.
[[nodiscard]] std::vector<float> mirror_identity(std::span<const float> identity);
[[nodiscard]] std::vector<float> symmetrize_identity(std::span<const float> identity);
[[nodiscard]] double mirror_identity_residual(std::span<const float> identity);
// GNM's mirror_indices: the source vertex each source vertex mirrors onto.
[[nodiscard]] std::span<const std::uint32_t> mirror_indices();
// For each expression_names() entry, its mirror partner (_l <-> _r, _lb <-> _rb, jaw_sideways_left
// <-> _right, mouth_left <-> mouth_right, tongue_left <-> tongue_right, eyes_look_left_l <->
// eyes_look_right_r ...; centre shapes map to themselves).
[[nodiscard]] std::span<const int> expression_mirror();
[[nodiscard]] std::vector<float> mirror_expression(std::span<const float> expression);

// ---- Landmarks and vertex groups (ADR-2630) -------------------------------------------------

// GNM's head_sparse_68 landmarks: three source vertices and barycentric weights each, in the
// 68-point (iBUG-style) order GNM's fitter uses.
struct Landmark {
    std::array<std::uint32_t, 3> vertex{};
    std::array<float, 3> weight{};
};
[[nodiscard]] std::span<const Landmark> landmark_definitions();
// The 68 landmarks on `source_vertices` (evaluate()'s output, or any mesh on GNM's topology).
[[nodiscard]] std::vector<math::Vec3> landmarks(std::span<const math::Vec3> source_vertices);

// GNM's 46 vertex groups ("skin", "upper_lip", "scleras", "corneas", "eye_sockets",
// "nose_region", "left_cheek_region", ...).
[[nodiscard]] std::span<const std::string> group_names();
// Source vertices of a group, ascending; empty when there is no such group.
[[nodiscard]] std::vector<std::uint32_t> group_vertices(std::string_view name);
[[nodiscard]] bool in_group(std::string_view name, std::uint32_t source_vertex);

// Where each identity component moves the face: its squared displacement shared out over GNM's
// facial region groups (forehead, brows, temples, orbits, zygomatic, nose, parotid, infraorbital,
// cheeks, lips, chin; the rest of the skin is "cranium_and_neck"), largest first.
struct RegionShare {
    std::string region;
    float share{0}; // 0 .. 1 of the component's skin motion
};
[[nodiscard]] std::vector<RegionShare> identity_regions(std::size_t component);
// The largest skin motion of a component per standard deviation (metres).
[[nodiscard]] float identity_reach(std::size_t component);

// ---- PCA expressions <-> FACS (ADR-2630) ----------------------------------------------------

[[nodiscard]] std::span<const std::string> pca_expression_names();
// FACS weights (expression_names() order) whose shape best matches GNM HEAD PCA `pca` over the
// skin, lower teeth and tongue (GNM's own expression mask), each kept within [min_weight,
// max_weight] (a bounded least-squares solve by projected Gauss-Seidel on the baked Gram matrix).
// `residual_m` is the RMS distance between the two shapes over the masked vertices.
struct FacsFromPcaOptions {
    float min_weight{0.0f};
    float max_weight{1.0f};
    int iterations{64};
    std::span<const float> warm_start{}; // optional starting weights (e.g. the previous frame's)
};
struct FacsFromPca {
    std::vector<float> weights;
    double residual_m{0};
};
[[nodiscard]] FacsFromPca facs_from_pca(std::span<const float> pca, const FacsFromPcaOptions& options = {});
// GNM's OpenXRToPCAConverter: (P'P + 1e-4 I)^-1 P' O facs.
[[nodiscard]] std::vector<float> pca_from_facs(std::span<const float> facs);
// The RMS skin distance (metres) between FACS pose `facs` and PCA expression `pca` over GNM's
// expression mask: the residual facs_from_pca reports, for any weights.
[[nodiscard]] double facs_pca_residual(std::span<const float> facs, std::span<const float> pca);

// ---- GNM's learned PCA -> OpenXR expression mapper (ADR-2633) ---------------------------------
// Google's gnm-expression-mapper-v4 (v4_0/tflite/gnm_head_pca_to_openxr, Apache-2.0), run in C++
// from data/gnm_expression_mapper.bin: an MLP over the landmark-region PCA coefficients for the
// 63 face weights and a separate MLP over the tongue coefficients for the 5 tongue weights, each
// in [0, 1]. It is what GNM Prediction uses to drive OpenXR rigs; it matches Google's LiteRT
// output to 1e-5 (tests/data/anatomy/gnm_expression_mapper_reference.bin). Unlike facs_from_pca it
// was trained for perceptual agreement rather than least skin distance; facs_pca_residual
// measures how far its pose is from the PCA shape. Weights in expression_names() order.
[[nodiscard]] std::vector<float> facs_from_pca_mapper(std::span<const float> pca);
// The mapper's outputs in its own file order, by name (used by the reference test).
[[nodiscard]] std::span<const std::string> expression_mapper_output_names();

// ---- FACS -> ARKit (ADR-2632) ---------------------------------------------------------------

// ARKit weights (anatomy::expression_names() order, each in [0, 1]) whose combined FACS recipe
// (mimic::arkit_recipe, as the engine's face layers and arkit_expressions() use) best matches the
// FACS pose `facs` over GNM's expression mask: min |O (R a - facs)|^2, R the 68 x 52 recipe
// matrix, by projected Gauss-Seidel on R'GR. The eight eyeLook channels rotate the eyeballs
// rather than the skin, so they are not solved here: they stay at `eye_look` (set them from the
// eye joints with eye_look_from_rotations) and only their skin recipe enters the fit, so gaze is
// never applied twice. `residual_m` is the RMS skin distance over the masked vertices.
struct ArkitFromFacs {
    std::vector<float> weights;
    double residual_m{0};
};
[[nodiscard]] ArkitFromFacs arkit_from_facs(std::span<const float> facs, std::span<const float> eye_look = {},
                                            int iterations = 64, std::span<const float> warm_start = {});
// The eight ARKit eyeLook weights ("eyeLookDownLeft", "eyeLookInLeft", "eyeLookOutLeft",
// "eyeLookUpLeft", then the Right four; expression_names() order within each eye) for eye-joint
// turns `left` and `right` (axis-angle, the same convention as Params::rotation[2], [3]) relative
// to the head: the gaze direction's pitch and yaw divided by the angles arkit_expressions() turns
// the eyeballs by (22 deg up, 25 deg down, 28 deg in and out), clamped to [0, 1].
[[nodiscard]] std::array<float, 8> eye_look_from_rotations(math::Vec3 left, math::Vec3 right);

// ---- Semantic sampler (ADR-2630) ------------------------------------------------------------
// GNM's conditional-VAE decoders (gnm.shape.semantic_sampler), run in C++. Latents are 64
// standard normals; conditions are class weights (normalised to sum 1). Random draws use Gamut's
// own deterministic generator (seeded), not NumPy's, so a seed gives the same head on every
// machine but not the same head as GNM's Python sampler with that seed.

enum class Gender : std::uint8_t { Female = 0, Male = 1 };
enum class Ethnicity : std::uint8_t { MiddleEastern = 0, Asian = 1, White = 2, Black = 3 };
inline constexpr std::size_t kSamplerLatent = 64;
inline constexpr std::size_t kSamplerExpressionLabels = 20;
// GNM's expression labels in its order: "surprise", "disgust", "suck", "compress_face",
// "stretch_face", "happy", "squint", "platysma", "blow", "funneler", "smile_wide", "corners_down",
// "pucker", "wink_left", "wink_right", "mouth_left", "mouth_right", "lips_roll_in", "snarl",
// "tongue_center".
[[nodiscard]] std::span<const std::string_view> sampler_expression_labels() noexcept;

struct IdentityCondition {
    std::array<float, 2> gender{0.5f, 0.5f};                 // Gender order
    std::array<float, 4> ethnicity{0.25f, 0.25f, 0.25f, 0.25f}; // Ethnicity order
};
// The decoder on an explicit latent (identity_names() order, 253 values).
[[nodiscard]] std::vector<float> decode_identity(std::span<const float> latent, const IdentityCondition& condition);
[[nodiscard]] std::vector<float> sample_identity(const IdentityCondition& condition, std::uint64_t seed);
// The expression decoder: 383 PCA coefficients for a latent and label weights.
[[nodiscard]] std::vector<float> decode_pca_expression(std::span<const float> latent, std::span<const float> labels);
// A sampled expression as FACS weights (facs_from_pca of the decoded PCA expression).
[[nodiscard]] std::vector<float> sample_expression(std::span<const float> labels, std::uint64_t seed);
// 64 standard normals from `seed` (splitmix64 + Box-Muller).
[[nodiscard]] std::vector<float> sampler_latent(std::uint64_t seed);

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

// ---- Anatomy checks (ADR-2630) --------------------------------------------------------------
// Geometry checks on evaluate()'s source vertices for a posed or expressive head: degenerate and
// flipped skin triangles against the rest head, eyelid skin inside the eyeballs, and teeth through
// the lips. Distances are in metres. The lid and lip checks take GNM's axes (+z forward), so pass
// an unrotated head (Params::rotation all zero). GNM's own expression shapes fold a few skin
// triangles in deep creases at full weight (brow_lowerer_l/r 35 each, lips_toward 30, measured on
// GNM's NumPy model), so a non-zero flipped count is not by itself a Gamut defect.
struct AnatomyReport {
    std::size_t degenerate_triangles{0}; // skin triangles with area below 1e-12 m^2
    std::size_t flipped_triangles{0};    // skin triangles whose normal turned more than 120 degrees
    std::size_t lid_in_eye{0};           // orbital skin vertices over 0.2 mm inside a fitted eyeball sphere
    float lid_depth{0};                  // deepest of those below the eyeball surface
    std::size_t lip_through_teeth{0};    // lip vertices behind the upper or lower incisors' front
    float eye_radius{0};                 // least-squares sclera sphere radius (mean of both)
};
[[nodiscard]] AnatomyReport check_anatomy(std::span<const math::Vec3> source_vertices, std::span<const float> identity = {});

} // namespace gamut::anatomy::gnm
