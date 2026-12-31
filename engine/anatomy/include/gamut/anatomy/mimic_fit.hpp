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

} // namespace gamut::anatomy::mimic
