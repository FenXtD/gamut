// SPDX-License-Identifier: Apache-2.0
// assets::model_triangles (ADR-2404): an imported model's meshes as one triangle list in the
// rest pose, as `gamut body --conform` hands GLB, FBX and .blend files to MIMIC's mesh conform.
#include "doctest.h"
#include "gamut/assets/importers.hpp"
#include "gamut/assets/model_file.hpp"
#include "gamut/core/fs.hpp"

#include <filesystem>
#include <ostream>

#include <cmath>
#include <span>

using namespace gamut;
using namespace gamut::assets;

namespace {

ModelMesh triangle_mesh(std::string name) {
    ModelMesh m;
    m.name = std::move(name);
    for (const math::Vec3 p : {math::Vec3{0, 0, 0}, math::Vec3{1, 0, 0}, math::Vec3{0, 1, 0}}) {
        render::Vertex3D v;
        v.position = p;
        m.data.vertices.push_back(v);
    }
    m.data.indices = {0, 1, 2, 0, 0, 1}; // the second triangle repeats a corner
    return m;
}

bool near(math::Vec3 a, math::Vec3 b) { return math::length(a - b) < 1e-4f; }

} // namespace

TEST_CASE("assets: model_triangles applies node transforms and keeps skinned meshes in bind pose") {
    CookedModel m;
    m.materials.emplace_back();
    m.meshes = {triangle_mesh("child"), triangle_mesh("skinned"), triangle_mesh("loose")};
    m.meshes[1].data.skin.resize(3);
    ModelNode root;
    root.name = "root";
    root.translation = {10, 0, 0};
    root.scale = {2, 2, 2};
    ModelNode child;
    child.name = "child";
    child.parent = 0;
    child.translation = {0, 1, 0};
    child.rotation = math::Quat::axis_angle({0, 0, 1}, 1.5707963f);
    child.meshes = {0};
    ModelNode body;
    body.name = "body";
    body.parent = 0;
    body.meshes = {1};
    body.skin = -1; // the skin stream alone marks it skinned
    m.nodes = {root, child, body};

    const ModelTriangles t = model_triangles(m);
    REQUIRE(t.indices.size() == 9); // one triangle per mesh; the degenerate ones dropped
    // child: rotate 90 degrees about Z, move up 1, then scale 2 and move by 10 along X.
    CHECK(near(t.positions[t.indices[0]], {10, 2, 0}));
    CHECK(near(t.positions[t.indices[1]], {10, 4, 0}));
    CHECK(near(t.positions[t.indices[2]], {8, 2, 0}));
    // skinned: bind-pose positions; loose (no node): as stored.
    CHECK(near(t.positions[t.indices[4]], {1, 0, 0}));
    CHECK(near(t.positions[t.indices[7]], {1, 0, 0}));

    // Non-finite corners and out-of-range indices are dropped.
    m.meshes[2].data.vertices[2].position.y = std::nanf("");
    m.meshes[0].data.indices = {0, 1, 7};
    CHECK(model_triangles(m).indices.size() == 3);
}

TEST_CASE("assets: model_triangles reads a model back from glTF the same way") {
    CookedModel m;
    m.materials.emplace_back();
    m.meshes = {triangle_mesh("tri")};
    ModelNode n;
    n.name = "moved";
    n.translation = {0, 0, -3};
    n.scale = {0.5f, 0.5f, 0.5f};
    n.meshes = {0};
    m.nodes = {n};
    const ModelTriangles before = model_triangles(m);
    auto text = export_gltf_json(m);
    REQUIRE(text.ok());
    auto back = import_gltf_memory({reinterpret_cast<const std::uint8_t*>(text->data()), text->size()}, "tri.gltf", {});
    REQUIRE_MESSAGE(back.ok(), (back.ok() ? "" : back.error().message));
    const ModelTriangles after = model_triangles(*back);
    REQUIRE(after.indices.size() == before.indices.size());
    for (std::size_t i = 0; i < before.indices.size(); ++i)
        CHECK(near(after.positions[after.indices[i]], before.positions[before.indices[i]]));
}

TEST_CASE("assets: load_model_triangles reads .gltf and .obj files and reports bad ones (ADR-2406)") {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "gamut_model_file_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    CookedModel m;
    m.materials.emplace_back();
    m.meshes = {triangle_mesh("tri")};
    ModelNode n;
    n.name = "moved";
    n.translation = {0, 2, 0};
    n.meshes = {0};
    m.nodes = {n};
    auto text = export_gltf_json(m);
    REQUIRE(text.ok());
    REQUIRE(fs::write_text_atomic(dir / "tri.GLTF", *text).ok()); // the extension's case does not matter
    auto g = load_model_triangles(dir / "tri.GLTF");
    REQUIRE_MESSAGE(g.ok(), (g.ok() ? "" : g.error().message));
    REQUIRE(g->indices.size() == 3);
    CHECK(near(g->positions[g->indices[1]], {1, 2, 0}));

    REQUIRE(fs::write_text_atomic(dir / "quad.obj", "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nf 1 2 3 4\n").ok());
    auto o = load_model_triangles(dir / "quad.obj");
    REQUIRE_MESSAGE(o.ok(), (o.ok() ? "" : o.error().message));
    CHECK(o->indices.size() == 6); // the quad as two triangles

    CHECK(model_triangles_supported(".Blend"));
    CHECK_FALSE(model_triangles_supported(".stl"));
    auto missing = load_model_triangles(dir / "none.glb");
    REQUIRE_FALSE(missing.ok());
    CHECK(missing.error().code == ErrorCode::NotFound);
    REQUIRE(fs::write_text_atomic(dir / "mesh.stl", "solid x\nendsolid x\n").ok());
    auto bad = load_model_triangles(dir / "mesh.stl");
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().code == ErrorCode::Unsupported);
    REQUIRE(fs::write_text_atomic(dir / "empty.obj", "v 0 0 0\n").ok());
    CHECK_FALSE(load_model_triangles(dir / "empty.obj").ok());
    std::filesystem::remove_all(dir);
}
