// SPDX-License-Identifier: Apache-2.0
// MSFT_lod at import (ADR-1369): levels that reuse LOD 0's vertex buffer become its MeshLods;
// levels with their own vertices stay separate meshes.
#include "gltf_writer.hpp"
#include "gamut/assets/importers.hpp"

#include "doctest.h"

#include <cstring>
#include <format>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;

namespace {

// A unit quad (4 vertices, 2 triangles) on node 0 whose MSFT_lod level (node 1, outside the
// scene) is one triangle. With `own_vertices` the level reads a copy of the positions instead
// of LOD 0's accessor. `error` < 0 leaves out "gamut_lod_error".
std::vector<std::uint8_t> lod_gltf(bool own_vertices, float error) {
    const float pos[12] = {-0.5f, 0, -0.5f, 0.5f, 0, -0.5f, 0.5f, 0, 0.5f, -0.5f, 0, 0.5f};
    const std::uint16_t idx[6] = {0, 2, 1, 0, 3, 2};
    const std::uint16_t lod[4] = {0, 2, 1, 0}; // 3 indices + padding
    std::vector<std::uint8_t> raw(48 + 12 + 8 + 48);
    std::memcpy(raw.data(), pos, 48);
    std::memcpy(raw.data() + 48, idx, 12);
    std::memcpy(raw.data() + 60, lod, 8);
    std::memcpy(raw.data() + 68, pos, 48);
    const std::string level_extras =
        error >= 0.0f ? std::format(R"(, "extras": {{"gamut_lod_error": {}}})", error) : std::string{};
    const std::string text = std::format(R"({{
  "asset": {{"version": "2.0"}},
  "extensionsUsed": ["MSFT_lod"],
  "buffers": [{{"byteLength": {0}, "uri": "data:application/octet-stream;base64,{1}"}}],
  "bufferViews": [
    {{"buffer": 0, "byteOffset": 0, "byteLength": 48}},
    {{"buffer": 0, "byteOffset": 48, "byteLength": 12, "target": 34963}},
    {{"buffer": 0, "byteOffset": 60, "byteLength": 6, "target": 34963}},
    {{"buffer": 0, "byteOffset": 68, "byteLength": 48}}
  ],
  "accessors": [
    {{"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3", "min": [-0.5, 0, -0.5], "max": [0.5, 0, 0.5]}},
    {{"bufferView": 1, "componentType": 5123, "count": 6, "type": "SCALAR"}},
    {{"bufferView": 2, "componentType": 5123, "count": 3, "type": "SCALAR"}},
    {{"bufferView": 3, "componentType": 5126, "count": 4, "type": "VEC3", "min": [-0.5, 0, -0.5], "max": [0.5, 0, 0.5]}}
  ],
  "materials": [{{"name": "Mat"}}],
  "meshes": [
    {{"name": "Quad", "primitives": [{{"attributes": {{"POSITION": 0}}, "indices": 1, "material": 0}}]}},
    {{"name": "Quad_LOD1", "primitives": [{{"attributes": {{"POSITION": {2}}}, "indices": 2, "material": 0}}]}}
  ],
  "nodes": [
    {{"name": "Quad", "mesh": 0, "extensions": {{"MSFT_lod": {{"ids": [1]}}}}, "extras": {{"MSFT_screencoverage": [0.5, 0]}}}},
    {{"name": "Quad_LOD1", "mesh": 1{3}}}
  ],
  "scenes": [{{"nodes": [0]}}], "scene": 0
}})",
                                         raw.size(), test::base64(raw), own_vertices ? 3 : 0, level_extras);
    return {text.begin(), text.end()};
}

} // namespace

TEST_CASE("glTF MSFT_lod: shared-vertex levels become the mesh's LODs (ADR-1369)") {
    assets::ModelImportSettings settings;
    for (const bool optimize : {true, false}) {
        CAPTURE(optimize);
        settings.optimize_meshes = optimize;
        // With the level's own error.
        auto model = assets::import_gltf_memory(lod_gltf(false, 0.02f), "lod.gltf", settings);
        REQUIRE(model.ok());
        REQUIRE(model->meshes.size() == 1); // the level is not a mesh of its own
        const render::MeshData& m = model->meshes[0].data;
        CHECK(m.indices.size() == 6);
        REQUIRE(m.lods.size() == 1);
        CHECK(m.lods[0].indices.size() == 3);
        CHECK(m.lods[0].error == doctest::Approx(0.02f));
        for (const std::uint32_t i : m.lods[0].indices) CHECK(i < m.vertices.size());
        CHECK(assets::validate_model(*model).ok());

        // Without it, from the switch coverage: the error that spans one pixel when the 1 m quad
        // covers half of a 1080-pixel screen.
        auto coverage = assets::import_gltf_memory(lod_gltf(false, -1.0f), "lod.gltf", settings);
        REQUIRE(coverage.ok());
        REQUIRE(coverage->meshes.size() == 1);
        REQUIRE(coverage->meshes[0].data.lods.size() == 1);
        CHECK(coverage->meshes[0].data.lods[0].error == doctest::Approx(1.0f / (0.5f * 1080.0f)));
    }

    // A level with its own vertices is imported as before: a separate mesh, no authored LODs.
    settings.optimize_meshes = true;
    auto own = assets::import_gltf_memory(lod_gltf(true, 0.02f), "lod.gltf", settings);
    REQUIRE(own.ok());
    CHECK(own->meshes.size() == 2);
    for (const auto& mesh : own->meshes)
        for (const render::MeshLod& l : mesh.data.lods) CHECK(l.error != doctest::Approx(0.02f));
}
