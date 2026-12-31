// SPDX-License-Identifier: Apache-2.0
// Read access to the hair the runtime grew (ADR-1934), for tools such as the Studio Hair panel
// that save it. Kept out of scene_rendering.hpp so tools include only what they use.
#pragma once
#include "gamut/core/hash.hpp"
#include "gamut/groom/component.hpp"

#include <optional>

namespace gamut::runtime {

class GpuAssetCache;

// A copy of the groom the viewport grew for `entity`'s `component` (guides and strands at rest,
// in its surface's space: the procedural head's, or mesh space for surface Mesh). nullopt until
// the hair has been drawn with the same build fields (groom::same_build), or when it failed.
[[nodiscard]] std::optional<groom::Groom> grown_groom(GpuAssetCache& cache, const Uuid& entity, const groom::GroomComponent& component);

} // namespace gamut::runtime
