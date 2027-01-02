// SPDX-License-Identifier: Apache-2.0
// MIMIC photo face fit (ADR-0670): solve a MIMIC head's identity, regional face shapes and
// expression from 2D face landmarks detected on a reference photo or render.
#pragma once
#include "gamut/anatomy/mimic.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::anatomy::mimic {

// MediaPipe Face Landmarker's 478 canonical points (468 face mesh + 10 iris) located on the MIMIC
// skin template: three render vertices, barycentric weights and the bake's view/identity spread.
// Built by tools/anatomy/fit/bake_landmarks.py; the detector itself never ships with Gamut.
struct LandmarkAnchor {
    std::array<std::uint32_t, 3> vertex{};
    std::array<float, 3> weight{};
    float spread_mm{0}; // median disagreement between bake views; large = less reliable
};
inline constexpr std::size_t kPhotoLandmarkCount = 478;
[[nodiscard]] std::span<const LandmarkAnchor> photo_landmarks() noexcept;
// Default per-landmark weight: 1 for eyes, lids, lips and nose, 0.7 for brows, 0.5 for the face
// oval (a silhouette, not a surface point), 0.35 for interpolated cheek and forehead points, 0 for
// the iris (gaze dependent).
[[nodiscard]] float photo_landmark_weight(std::size_t index) noexcept;

// Landmarks seen in one image, in pixels (x right, y down), in MediaPipe order.
struct PhotoLandmarks {
    std::vector<std::array<float, 2>> points; // kPhotoLandmarkCount entries
    std::vector<float> weights;               // optional, multiplies photo_landmark_weight (0 = occluded)
    // Optional ARKit weights observed in the photo (expression_names() order, for example
    // MediaPipe's blendshape scores). The fit starts from them and is pulled toward them.
    std::vector<float> expression;
};

struct PhotoFitOptions {
    int iterations{8};              // outer iterations (each regenerates the body and its Jacobian)
    bool identity{true};            // solve head identity components 20..39
    bool face_shapes{true};         // solve the regional face shapes (ADR-0629, ADR-0631, ADR-0636)
    bool expression{true};          // solve the expression channels that change the landmarks
    float identity_prior{0.02f};    // Tikhonov weight per identity component, toward the start value
    float face_prior{0.01f};        // per face shape (range -1..1), toward the start value
    float expression_prior{0.05f};  // pull toward PhotoLandmarks::expression (or 0)
    float face_limit{1.0f};         // |face shape| bound
    float identity_limit{2.5f};     // |identity| bound
    // Expression channels the fit may change (empty = the 29 lid, brow, mouth and jaw channels).
    // Restrict it when a stylised face makes the detector read proportions as an expression, for
    // example a small mouth as mouthPucker.
    std::vector<std::string_view> channels;
    bool sliding_contour{true};     // face-oval points follow the silhouette after the first iteration
    // GNM head components (Params::gnm, ADR-1361) solved alongside, the first `gnm_components` of
    // GNM's 113 scan-learned head components (ADR-2625). GNM spans face shapes MHR's 20 head
    // components do not (narrow ovals, eyelid and lip forms); 0 keeps the ADR-0670 fit.
    int gnm_components{0};
    float gnm_prior{0.02f};         // per component (standard deviations), toward the start value
    float gnm_limit{3.0f};          // |component| bound
};

struct PhotoFitResult {
    Params params;                       // start params with the solved head identity and face shapes
    std::vector<float> expression;       // expression_names() order
    float rms_start{0}, rms{0};          // weighted landmark error, % of the photo's eye spacing
    math::Quat rotation;                 // head rotation seen by the camera (scaled orthographic)
    float scale{0};                      // pixels per metre
    std::array<float, 2> offset{};       // pixels
    int iterations{0};
    std::vector<std::array<float, 2>> projected; // fitted landmarks in the photo, for overlays
};

// Gauss-Newton with a scaled-orthographic camera. About 0.4 s per iteration on 2 cores.
[[nodiscard]] PhotoFitResult fit_photo(const PhotoLandmarks& photo, const Params& start = {},
                                       const PhotoFitOptions& options = {});

// ---- Mesh conform (ADR-2401) -------------------------------------------------------------
// Fit a MIMIC character to any triangle mesh (a scan, a sculpt, a photogrammetry head or a
// character from another tool), whatever its topology, as MetaHuman Creator's Mesh to MetaHuman
// does. The result is ordinary Params (identity, proportions, girths, GNM head components, face
// shapes and Head Sculpt handles), so the conformed character keeps every MIMIC system (rig,
// expressions, eyes, mouth, hair, skin bake, LODs) and round-trips through .gbody.
struct ConformMesh {
    std::vector<math::Vec3> positions;  // any units and orientation (see ConformOptions::align)
    std::vector<std::uint32_t> indices; // triangles; winding does not matter
};

enum class ConformRegion : std::uint8_t {
    Body, // the mesh is a whole standing body (A or T pose): body, then head
    Head, // the mesh is a head (with or without neck and shoulders): head identity and face only
};

struct ConformOptions {
    ConformRegion region{ConformRegion::Body};
    // Find the similarity (rotation, scale, offset) that puts the mesh on MIMIC: tries Y-up and
    // Z-up and four facings, then refines by trimmed closest-point iterations. false: the mesh is
    // already in MIMIC's frame (metres, Y up, facing +Z, standing on Y = 0) and only the offset is
    // refined.
    bool align{true};
    // Body region: set Params::height_cm so the character has the mesh's size, reading the mesh
    // in `units_per_metre` (1 = metres, 100 = centimetres). 0 = keep the start height.
    float units_per_metre{1.0f};
    bool identity{true};    // MHR identity components (body, head and hands)
    bool proportions{true}; // skeletal proportion groups (Body region)
    bool girths{true};      // local girths and the belly (Body region)
    bool gnm{true};         // GNM head components (ADR-1361)
    bool face_shapes{true}; // regional face shapes (ADR-0629)
    bool sculpt{true};      // Head Sculpt handles (ADR-1641) for what the spaces above miss
    int iterations{4};      // correspondence updates per stage
    int samples{3000};      // MIMIC surface samples per stage (the target gets 16 times as many)
    float trim{0.9f};       // fraction of closest-point pairs kept (the rest are outliers)
    float prior{1.0f};      // scales every stage's pull toward the population mean
    // ADR-2403: after the parameter stages, fill Params::residual with per-vertex offsets so the
    // surface reaches what the spaces cannot (stylised and non-human shapes, a scan's detail).
    // Off by default: the result is then no longer a pure point in the parameter spaces.
    // ADR-2405: Body region: also fit joint rotations (spine, neck, head, shoulders, arms, hands,
    // legs and feet), so the mesh may stand in any pose, not only A or T. The shape comes back in
    // MIMIC's rest pose and ConformResult::pose_turns holds the pose.
    bool pose{false};
    bool residual{false};
    float residual_smoothing{0.3f}; // neighbour weight against the data term (0.05 .. 20)
};

struct ConformStage {
    std::string_view name; // "align", then "body", "local", "head", "sculpt" (Body) or "identity", "head", "sculpt" (Head), then "residual"
    int variables{0};
    float rms_mm{0};       // symmetric surface distance after the stage
};

struct ConformResult {
    bool ok{false};
    std::string error;
    Params params;
    // Target point x maps onto the conformed character (before the height change) as
    // scale * rotation.rotate(x) + offset.
    float scale{1};
    math::Quat rotation;
    math::Vec3 offset;
    // ConformOptions::pose: per joint (Body::joints order), the turn in rest world axes that
    // anatomy::pose_from_turns(body.joints, pose_turns) takes to the mesh's pose. Empty otherwise.
    std::vector<math::Quat> pose_turns;
    // The finished character (generate(params)) is `height_scale` times the conformed one: the
    // height change above. A target point x lands on the finished character at
    // height_scale * (scale * rotation.rotate(x) + offset) (ADR-2407).
    float height_scale{1};
    float rms_start_mm{0}; // after alignment, on the start body
    float rms_mm{0};       // on the conformed body
    std::vector<ConformStage> stages;
    double milliseconds{0};
};

// Deterministic for the same mesh and options. About 5-15 s for a body on 2 cores.
[[nodiscard]] ConformResult conform(const ConformMesh& target, const Params& start = {},
                                    const ConformOptions& options = {});
// The symmetric trimmed RMS distance (mm) between `target` (already in MIMIC's frame) and the
// skin of `body` (`region` restricts the body side), as conform() reports it.
[[nodiscard]] float conform_distance_mm(const ConformMesh& target, const Body& body,
                                        ConformRegion region = ConformRegion::Body, int samples = 4000);

// Reads the triangles of a Wavefront OBJ file: `v` positions and `f` faces (v, v/vt, v//vn and
// v/vt/vn references, negative indices, polygons fan-triangulated, `\` line continuations).
// Everything else (normals, texture coordinates, groups, materials, lines) is ignored. Returns
// false with a message for malformed numbers, references to missing vertices or no faces.
[[nodiscard]] bool read_obj(std::string_view text, ConformMesh& out, std::string& error);
// Mesh units per metre for ConformOptions::units_per_metre, guessed from the mesh's largest extent
// against a typical adult (1.75 m tall) or head (0.25 m): 1 (metres), 39.37 (inches), 100 (cm) or
// 1000 (mm). 0 for an empty or non-finite mesh.
[[nodiscard]] float guess_units_per_metre(const ConformMesh& mesh, ConformRegion region = ConformRegion::Body);

// ---- Texture transfer (ADR-2407) ---------------------------------------------------------
// Carries a textured mesh's colour onto a baked MIMIC body's skin map, as MetaHuman 5.8's
// Mesh to MetaHuman keeps a scan's texture: every skin texel finds the nearest point of the mesh
// (within max_distance_mm and facing the same way) and takes the colour of the mesh's texture
// there. Texels the mesh does not reach keep MIMIC's own colour, tinted by the average ratio
// between the scan and MIMIC where both exist, so the edge between them does not jump.
struct TexturedMesh {
    std::vector<math::Vec3> positions;
    std::vector<std::array<float, 2>> uvs; // one per position; row 0 of the image is v = 0 (glTF)
    std::vector<std::uint32_t> indices;    // triangles
    Texture image;                         // RGBA8, sRGB colour
};

// Where a target point goes on the finished body: height_scale * (scale * rotation.rotate(x) + offset).
struct MeshPlacement {
    float scale{1};
    math::Quat rotation;
    math::Vec3 offset;
    float height_scale{1};
    [[nodiscard]] math::Vec3 apply(math::Vec3 x) const noexcept { return (rotation.rotate(x) * scale + offset) * height_scale; }
};
// The placement conform() found for its target.
[[nodiscard]] MeshPlacement placement_of(const ConformResult& result) noexcept;

struct TextureTransferOptions {
    MeshPlacement placement;      // the mesh's frame to the body's (identity: already in place)
    // ConformResult::pose_turns for a mesh fitted with pose: the body is posed the same way
    // before the lookup. Empty = the body as it is.
    std::vector<math::Quat> pose_turns;
    float max_distance_mm{12.0f}; // farther texels keep MIMIC's colour; 3 .. 100
    float min_facing{0.3f};       // |cos| between the body normal and the mesh triangle's, 0 .. 1
    // 0 takes the scan's colour as it is. 1 keeps MIMIC's fine detail (pores, creases, lips) and
    // takes only the scan's colour at the scale of detail_mm. In between blends the two.
    float keep_detail{0.0f};
    float detail_mm{8.0f};        // 2 .. 40
    bool tint_uncovered{true};    // tint the texels the mesh does not reach (see above)
};

struct TextureTransferResult {
    bool ok{false};
    std::string error;
    float coverage{0};      // share of skin texels that took the mesh's colour (0 .. 1)
    float mean_distance_mm{0}; // over those texels
    std::array<float, 3> tint{1, 1, 1}; // the ratio applied to uncovered texels (linear RGB)
    double milliseconds{0};
};

// Writes into the texture parts[0].base_color_texture names (bake_materials first). The skin's
// other maps and the wrinkle colour maps are left as they are. Fails for a body without a baked
// skin map or a mesh without triangles, UVs or image. About 1-3 s for a 2048 map on 2 cores.
[[nodiscard]] TextureTransferResult transfer_texture(Body& body, const TexturedMesh& mesh,
                                                     const TextureTransferOptions& options = {});

} // namespace gamut::anatomy::mimic
