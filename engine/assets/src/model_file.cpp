// SPDX-License-Identifier: Apache-2.0
// load_model_triangles (ADR-2406): format dispatch in front of model_triangles (ADR-2404).
#include "gamut/assets/model_file.hpp"

#include "gamut/assets/blend_import.hpp"
#include "gamut/assets/importers.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <string>

namespace gamut::assets {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

} // namespace

bool model_triangles_supported(std::string_view extension) noexcept {
    const std::string e = lower(extension);
    return e == ".glb" || e == ".gltf" || e == ".fbx" || e == ".obj" || e == ".blend";
}

Result<ModelTriangles> load_model_triangles(const fs::Path& path) {
    const std::string name = path.filename().string();
    const std::string ext = lower(path.extension().string());
    if (!model_triangles_supported(ext))
        return make_error(ErrorCode::Unsupported, std::format("{}: not a .glb, .gltf, .fbx, .obj or .blend file", name));
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return make_error(ErrorCode::NotFound, std::format("'{}' does not exist", path.string()));
    ModelImportSettings settings;
    settings.import_textures = false;
    settings.lods = 0;
    const fs::Path sandbox = std::filesystem::absolute(path, ec).parent_path();
    Result<CookedModel> model = ext == ".fbx" || ext == ".obj" ? import_fbx(path, settings, sandbox)
                                : ext == ".blend"              ? import_blend(path, settings)
                                                               : import_gltf(path, settings, sandbox);
    if (!model) return make_error(model.error().code, std::format("{}: {}", name, model.error().message));
    ModelTriangles tris = model_triangles(*model);
    if (tris.indices.empty()) return make_error(ErrorCode::InvalidArgument, std::format("{}: the file has no triangles", name));
    return tris;
}

} // namespace gamut::assets
