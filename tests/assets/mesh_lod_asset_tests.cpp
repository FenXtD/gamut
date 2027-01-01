// SPDX-License-Identifier: Apache-2.0
// Mesh LODs in the asset pipeline (Slice 54, ADR-0049): cooked v6 keeps LODs and rejects corrupt
// ones; the glTF importer optimises meshes and builds LODs per the model import settings.
#include "doctest.h"
#include "gamut/assets/cooked.hpp"
#include "gamut/assets/database.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/core/json.hpp"
#include "gamut/render/virtual_geometry.hpp"

#include <algorithm>
#include <ostream>

#include <filesystem>

using namespace gamut;
using namespace gamut::assets;

namespace {

CookedModel dense_ball() {
    CookedModel m;
    ModelMaterial mat;
    mat.name = "Ball";
    m.materials.push_back(mat);
    m.meshes.push_back({"Ball#0", render::make_uv_sphere(1.0f, 48, 24), 0});
    ModelNode node;
    node.name = "Ball";
    node.meshes = {0};
    m.nodes.push_back(node);
    return m;
}

struct TempDir {
    fs::Path path;
    explicit TempDir(const char* name) {
        path = std::filesystem::temp_directory_path() / (std::string(name) + "_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

} // namespace

TEST_CASE("assets: cooked model v6 keeps mesh LODs and rejects corrupt ones") {
    CookedModel model = dense_ball();
    REQUIRE(render::generate_lods(model.meshes[0].data) == 3);
    CookedHeader h;
    const auto bytes = serialize(h, model);
    auto back = deserialize_model(bytes);
    REQUIRE(back.ok());
    const auto& lods = back->meshes[0].data.lods;
    REQUIRE(lods.size() == 3);
    for (std::size_t i = 0; i < lods.size(); ++i) {
        CHECK(lods[i].indices == model.meshes[0].data.lods[i].indices);
        CHECK(lods[i].error == model.meshes[0].data.lods[i].error);
    }
    for (std::size_t n = 0; n < bytes.size(); n += 997) CHECK_FALSE(deserialize_model(std::span(bytes.data(), n)).ok());

    auto rejects = [&](auto&& mutate) {
        CookedModel bad = model;
        mutate(bad);
        CHECK_FALSE(deserialize_model(serialize(h, bad)).ok());
    };
    rejects([](CookedModel& m) { m.meshes[0].data.lods[1].indices.pop_back(); });     // not triangles
    rejects([](CookedModel& m) { m.meshes[0].data.lods[0].indices[0] = 1u << 30; });  // out of range
    rejects([](CookedModel& m) { m.meshes[0].data.lods[2].error = -1.0f; });          // negative error
    rejects([](CookedModel& m) { m.meshes[0].data.lods.resize(render::kMaxMeshLods); }); // too many

    // Older cooked versions are reported as a version mismatch (the database re-imports them).
    auto old = bytes;
    old[5] = 5;
    auto r = deserialize_model(old);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().code == ErrorCode::VersionMismatch);
}

TEST_CASE("assets: the glTF importer optimises meshes and builds LODs") {
    TempDir dir("gamut_lod_import");
    const fs::Path file = dir.path / "ball.gltf";
    REQUIRE(export_gltf(dense_ball(), file).ok());
    const std::size_t full = dense_ball().meshes[0].data.triangle_count();

    auto imported = import_gltf(file, {}, dir.path);
    REQUIRE(imported.ok());
    const render::MeshData& mesh = imported->meshes[0].data;
    CHECK(mesh.triangle_count() == full);
    REQUIRE(mesh.lods.size() == 3);
    CHECK(mesh.lods.back().indices.size() / 3 < full / 4);

    ModelImportSettings one;
    one.lods = 1;
    auto single = import_gltf(file, one, dir.path);
    REQUIRE(single.ok());
    CHECK(single->meshes[0].data.lods.size() == 1);

    ModelImportSettings raw;
    raw.optimize_meshes = false;
    auto plain = import_gltf(file, raw, dir.path);
    REQUIRE(plain.ok());
    CHECK(plain->meshes[0].data.lods.empty());
    CHECK(plain->meshes[0].data.triangle_count() == full);

    // Settings round trip; defaults are not written, so existing .meta files stay unchanged.
    CHECK(ModelImportSettings{}.to_json().find("optimize_meshes") == nullptr);
    CHECK(ModelImportSettings{}.to_json().find("lods") == nullptr);
    ModelImportSettings custom;
    custom.optimize_meshes = false;
    custom.lods = 5;
    custom.lod_error = 0.1f;
    const auto parsed = ModelImportSettings::from_json(custom.to_json());
    CHECK_FALSE(parsed.optimize_meshes);
    CHECK(parsed.lods == 5);
    CHECK(parsed.lod_error == doctest::Approx(0.1f));
    auto clamped = ModelImportSettings::from_json(json::parse(R"({"lods": 99, "lod_error": -3})").value());
    CHECK(clamped.lods == render::kMaxMeshLods - 1);
    CHECK(clamped.lod_error == doctest::Approx(0.05f));
}

TEST_CASE("assets: virtual geometry is cooked with static meshes on request (ADR-0702)") {
    TempDir dir("gamut_vg_import");
    const fs::Path file = dir.path / "ball.gltf";
    REQUIRE(export_gltf(dense_ball(), file).ok());
    const std::size_t full = dense_ball().meshes[0].data.triangle_count();

    // Off by default; on, a mesh below the triangle threshold is left alone.
    auto plain = import_gltf(file, {}, dir.path);
    REQUIRE(plain.ok());
    CHECK(plain->meshes[0].data.virtual_geometry == nullptr);
    ModelImportSettings vgs;
    vgs.virtual_geometry = true;
    vgs.virtual_geometry_min_triangles = static_cast<std::uint32_t>(full + 1);
    auto small = import_gltf(file, vgs, dir.path);
    REQUIRE(small.ok());
    CHECK(small->meshes[0].data.virtual_geometry == nullptr);
    vgs.virtual_geometry_min_triangles = 64;
    auto imported = import_gltf(file, vgs, dir.path);
    REQUIRE(imported.ok());
    const render::MeshData& mesh = imported->meshes[0].data;
    REQUIRE(mesh.virtual_geometry != nullptr);
    CHECK(mesh.virtual_geometry->vertex_count == mesh.vertices.size());
    CHECK(render::validate_virtual_geometry(*mesh.virtual_geometry).empty());
    CHECK(mesh.lods.size() == 3); // the LOD chain stays as the fallback

    // Cooked round trip: identical hierarchy; the skeleton-only reader skips it.
    CookedHeader h;
    const auto bytes = serialize(h, *imported);
    auto back = deserialize_model(bytes);
    REQUIRE(back.ok());
    const auto& vg = back->meshes[0].data.virtual_geometry;
    REQUIRE(vg != nullptr);
    CHECK(render::serialize_virtual_geometry(*vg) == render::serialize_virtual_geometry(*mesh.virtual_geometry));
    CHECK(deserialize_model_skeleton(bytes).ok());
    for (std::size_t n = 0; n < bytes.size(); n += 1201) CHECK_FALSE(deserialize_model(std::span(bytes.data(), n)).ok());

    // A hierarchy that does not describe the mesh's vertices is rejected.
    CookedModel bad = *imported;
    bad.meshes[0].data.vertices.pop_back();
    for (auto& i : bad.meshes[0].data.indices) i = std::min<std::uint32_t>(i, static_cast<std::uint32_t>(bad.meshes[0].data.vertices.size() - 1));
    for (auto& l : bad.meshes[0].data.lods) l.indices = {0, 1, 2};
    CHECK_FALSE(deserialize_model(serialize(h, bad)).ok());

    // Settings round trip; defaults are not written.
    CHECK(ModelImportSettings{}.to_json().find("virtual_geometry") == nullptr);
    const auto parsed = ModelImportSettings::from_json(vgs.to_json());
    CHECK(parsed.virtual_geometry);
    CHECK(parsed.virtual_geometry_min_triangles == 64);
}
