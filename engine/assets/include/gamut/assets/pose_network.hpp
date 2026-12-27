// SPDX-License-Identifier: Apache-2.0
#pragma once
// Run-time pose-corrective networks (ADR-1378): the glTF GAMUT_pose_correctives extension MIMIC
// writes (anatomy::mimic::pose_network_blob documents the "GPCN" layout), parsed into a
// ModelPoseNetwork and evaluated every frame from the posed skin, so any animation - clips, IK,
// Studio poses, physics - gets the corrective offsets, not only the pose presets.
#include "gamut/assets/cooked.hpp"

#include <span>
#include <string>
#include <vector>

namespace gamut::assets {

// Parses a GPCN blob. `vertex_positions` receives the per-vertex position map of the glTF vertex
// buffer the blob was written for (~0u = not driven). `skin_joints` bounds the driver indices.
[[nodiscard]] Result<ModelPoseNetwork> parse_pose_network(std::span<const std::uint8_t> blob, std::size_t skin_joints,
                                                          std::vector<std::uint32_t>& vertex_positions);

// Empty when `net` is consistent with a skin of `skin_joints` joints; else what is wrong.
[[nodiscard]] std::string validate_pose_network(const ModelPoseNetwork& net, std::size_t skin_joints);

// Offsets of every network position (model units, bind frame) for skin matrices `skin` (one per
// skin joint: joint world x inverse bind, in any common frame - a global rotation cancels; scale
// is removed). Returns a signature of the hidden activations (equal signatures: equal offsets),
// and 0 when the pose has no visible correction (no unit moves a vertex 0.1 micrometre).
std::uint64_t pose_network_offsets(const ModelPoseNetwork& net, std::span<const math::Mat4> skin,
                                   std::vector<math::Vec3>& offsets);

// Adds `offsets` (from pose_network_offsets) to `vertices` through the mesh's position map.
void apply_pose_offsets(std::span<render::Vertex3D> vertices, std::span<const std::uint32_t> pose_positions,
                        std::span<const math::Vec3> offsets);

} // namespace gamut::assets
