// SPDX-License-Identifier: Apache-2.0
// Triangles of a model file on disk (ADR-2406): the one loader behind `gamut body --conform` and the
// Character Creator's Conform card, so both read the same formats the same way.
#pragma once
#include "gamut/assets/cooked.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/result.hpp"

#include <string_view>

namespace gamut::assets {

// True for the extensions load_model_triangles reads: .glb, .gltf, .fbx, .obj and .blend (any case).
[[nodiscard]] bool model_triangles_supported(std::string_view extension) noexcept;

// Imports `path` without textures or LODs and returns model_triangles() of it: every mesh in the
// rest pose, in Gamut space (Y up, metres for glTF and FBX; OBJ keeps its own units). .glb and
// .gltf go through import_gltf, .fbx and .obj through import_fbx (ufbx), .blend through
// import_blend (needs Blender). External files must sit in the file's folder. Fails when the file
// is missing, the extension is not one of the above, the import fails or no triangle is left.
[[nodiscard]] Result<ModelTriangles> load_model_triangles(const fs::Path& path);

} // namespace gamut::assets
