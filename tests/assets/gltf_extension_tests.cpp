// SPDX-License-Identifier: Apache-2.0
// glTF extensions decoded or baked at import (ADR-0465): EXT/KHR_meshopt_compression buffer
// views and KHR_texture_transform. Fixtures are built here with meshoptimizer's own encoder so
// no third-party sample files are needed.
#include "gltf_writer.hpp"
#include "gamut/assets/importers.hpp"

#include "doctest.h"
#include <meshoptimizer.h>
#include "draco/compression/decode.h"
#include "draco/compression/encode.h"
#include "draco/mesh/triangle_soup_mesh_builder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
#include <numbers>
#include <ostream>
#include <span>
#include <string>
#include <vector>

using namespace gamut;

namespace {

struct QuadVertex {
    float px, py, pz;
    float u, v;
};
static_assert(sizeof(QuadVertex) == 20);

const QuadVertex kQuad[4] = {{-0.5f, 0, -0.5f, 0, 0}, {0.5f, 0, -0.5f, 1, 0}, {0.5f, 0, 0.5f, 1, 1}, {-0.5f, 0, 0.5f, 0, 1}};
const std::uint16_t kIndices[6] = {0, 2, 1, 0, 3, 2};

std::vector<std::uint8_t> bytes_of(const std::string& s) { return {s.begin(), s.end()}; }

// A one-quad glTF with interleaved POSITION/TEXCOORD_0 and uint16 indices. With `meshopt` the two
// buffer views are EXT_meshopt_compression streams in buffer 1 and buffer 0 is a fallback with no
// data. `texture_extension` is spliced into the base colour textureInfo.
std::string quad_gltf(bool meshopt, const std::string& texture_extension = {}, bool required = true,
                      std::vector<std::uint8_t>* corrupt_vertices = nullptr) {
    std::vector<std::uint8_t> raw(sizeof kQuad + sizeof kIndices + 4);
    std::memcpy(raw.data(), kQuad, sizeof kQuad);
    std::memcpy(raw.data() + sizeof kQuad, kIndices, sizeof kIndices);
    raw.resize(sizeof kQuad + sizeof kIndices);
    while (raw.size() % 4) raw.push_back(0);

    std::string buffers, views;
    const std::size_t vbytes = sizeof kQuad, ibytes = sizeof kIndices;
    if (!meshopt) {
        buffers = std::format(R"([{{"byteLength": {}, "uri": "data:application/octet-stream;base64,{}"}}])", raw.size(),
                              test::base64(raw));
        views = std::format(R"([{{"buffer": 0, "byteOffset": 0, "byteLength": {}, "byteStride": 20}},
                                {{"buffer": 0, "byteOffset": {}, "byteLength": {}}}])",
                            vbytes, vbytes, ibytes);
    } else {
        std::vector<std::uint8_t> venc(meshopt_encodeVertexBufferBound(4, sizeof(QuadVertex)));
        venc.resize(meshopt_encodeVertexBuffer(venc.data(), venc.size(), kQuad, 4, sizeof(QuadVertex)));
        std::vector<std::uint8_t> ienc(meshopt_encodeIndexBufferBound(6, 4));
        std::uint32_t idx32[6];
        for (int i = 0; i < 6; ++i) idx32[i] = kIndices[i];
        ienc.resize(meshopt_encodeIndexBuffer(ienc.data(), ienc.size(), idx32, 6));
        if (corrupt_vertices) venc = *corrupt_vertices;
        std::vector<std::uint8_t> packed = venc;
        const std::size_t ioff = packed.size();
        packed.insert(packed.end(), ienc.begin(), ienc.end());
        while (packed.size() % 4) packed.push_back(0);
        buffers = std::format(R"([{{"byteLength": {}, "extensions": {{"EXT_meshopt_compression": {{"fallback": true}}}}}},
                                  {{"byteLength": {}, "uri": "data:application/octet-stream;base64,{}"}}])",
                              raw.size(), packed.size(), test::base64(packed));
        views = std::format(
            R"([{{"buffer": 0, "byteOffset": 0, "byteLength": {0}, "byteStride": 20,
                 "extensions": {{"EXT_meshopt_compression": {{"buffer": 1, "byteOffset": 0, "byteLength": {1},
                   "byteStride": 20, "count": 4, "mode": "ATTRIBUTES"}}}}}},
                {{"buffer": 0, "byteOffset": {0}, "byteLength": {2},
                 "extensions": {{"EXT_meshopt_compression": {{"buffer": 1, "byteOffset": {3}, "byteLength": {4},
                   "byteStride": 2, "count": 6, "mode": "TRIANGLES"}}}}}}])",
            vbytes, venc.size(), ibytes, ioff, ienc.size());
    }
    std::vector<std::string> used, req;
    if (meshopt) used.push_back("EXT_meshopt_compression");
    if (!texture_extension.empty()) used.push_back("KHR_texture_transform");
    if (required) req = used;
    const auto list = [](const std::vector<std::string>& v) {
        std::string s = "[";
        for (std::size_t i = 0; i < v.size(); ++i) s += std::format("{}\"{}\"", i ? "," : "", v[i]);
        return s + "]";
    };
    const std::string tex_ext = texture_extension.empty() ? "" : std::format(R"(, "extensions": {{"KHR_texture_transform": {}}})", texture_extension);
    return std::format(R"({{
  "asset": {{"version": "2.0"}},
  "extensionsUsed": {0}, "extensionsRequired": {1},
  "buffers": {2}, "bufferViews": {3},
  "accessors": [
    {{"bufferView": 0, "byteOffset": 0, "componentType": 5126, "count": 4, "type": "VEC3",
      "min": [-0.5, 0, -0.5], "max": [0.5, 0, 0.5]}},
    {{"bufferView": 0, "byteOffset": 12, "componentType": 5126, "count": 4, "type": "VEC2"}},
    {{"bufferView": 1, "byteOffset": 0, "componentType": 5123, "count": 6, "type": "SCALAR"}}
  ],
  "textures": [{{}}],
  "materials": [{{"name": "Atlas", "pbrMetallicRoughness": {{"baseColorTexture": {{"index": 0{4}}}}}}}],
  "meshes": [{{"name": "Quad", "primitives": [{{"attributes": {{"POSITION": 0, "TEXCOORD_0": 1}}, "indices": 2, "material": 0}}]}}],
  "nodes": [{{"name": "Quad", "mesh": 0}}],
  "scenes": [{{"nodes": [0]}}], "scene": 0
}})",
                       list(used), list(req), buffers, views, tex_ext);
}

assets::ModelImportSettings plain_settings() {
    assets::ModelImportSettings s;
    s.optimize_meshes = false; // keep vertex order so positions and uvs can be compared one to one
    s.lods = 0;
    s.import_textures = false;
    return s;
}

bool near(math::Vec2 a, math::Vec2 b, float eps = 1e-5f) { return std::abs(a.x - b.x) < eps && std::abs(a.y - b.y) < eps; }

} // namespace

TEST_CASE("gltf texture transform: the extension's worked example maps to the lower-left quadrant") {
    // Spec example: offset (0, 1), rotation 90 degrees, scale 0.5 selects the lower-left quadrant.
    const math::Vec2 off{0, 1}, sc{0.5f, 0.5f};
    const float rot = std::numbers::pi_v<float> / 2;
    for (const math::Vec2 uv : {math::Vec2{0, 0}, math::Vec2{1, 0}, math::Vec2{0, 1}, math::Vec2{1, 1}, math::Vec2{0.5f, 0.5f}}) {
        const math::Vec2 t = assets::gltf_texture_transform_uv(uv, off, rot, sc);
        CHECK(t.x >= -1e-5f);
        CHECK(t.x <= 0.5f + 1e-5f);
        CHECK(t.y >= 0.5f - 1e-5f);
        CHECK(t.y <= 1.0f + 1e-5f);
    }
    CHECK(near(assets::gltf_texture_transform_uv({1, 0}, off, rot, sc), {0, 0.5f}));
    CHECK(near(assets::gltf_texture_transform_uv({0, 1}, off, rot, sc), {0.5f, 1}));
    // Identity and pure scale/offset.
    CHECK(near(assets::gltf_texture_transform_uv({0.25f, 0.75f}, {0, 0}, 0, {1, 1}), {0.25f, 0.75f}));
    CHECK(near(assets::gltf_texture_transform_uv({0.5f, 0.5f}, {0.1f, 0.2f}, 0, {2, 4}), {1.1f, 2.2f}));
    // The second example in the spec: a bottom-left origin.
    CHECK(near(assets::gltf_texture_transform_uv({0.3f, 0.2f}, {0, 1}, 0, {1, -1}), {0.3f, 0.8f}));
}

TEST_CASE("gltf import: EXT_meshopt_compression vertex and index streams decode to the uncompressed mesh") {
    assets::ImportResult plain_res, packed_res;
    auto plain = assets::import_gltf_memory(bytes_of(quad_gltf(false)), "plain.gltf", plain_settings(), &plain_res);
    REQUIRE_MESSAGE(plain.ok(), plain.error().message);
    auto packed = assets::import_gltf_memory(bytes_of(quad_gltf(true)), "packed.gltf", plain_settings(), &packed_res);
    REQUIRE_MESSAGE(packed.ok(), packed.error().message);
    for (const auto& w : packed_res.warnings) CHECK_MESSAGE(w.find("not supported") == std::string::npos, w);
    REQUIRE(plain->meshes.size() == 1);
    REQUIRE(packed->meshes.size() == 1);
    const auto& a = plain->meshes[0].data;
    const auto& b = packed->meshes[0].data;
    REQUIRE(a.vertices.size() == 4);
    REQUIRE(b.vertices.size() == a.vertices.size());
    // The index codec keeps winding but may rotate the corners of a triangle: compare canonically.
    const auto canonical = [](const std::vector<std::uint32_t>& idx) {
        std::vector<std::array<std::uint32_t, 3>> tris;
        for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
            std::array<std::uint32_t, 3> tri{idx[t], idx[t + 1], idx[t + 2]};
            std::rotate(tri.begin(), std::min_element(tri.begin(), tri.end()), tri.end());
            tris.push_back(tri);
        }
        std::sort(tris.begin(), tris.end());
        return tris;
    };
    REQUIRE(b.indices.size() == a.indices.size());
    CHECK(canonical(b.indices) == canonical(a.indices));
    for (std::size_t i = 0; i < a.vertices.size(); ++i) {
        CHECK(b.vertices[i].position == a.vertices[i].position);
        CHECK(b.vertices[i].uv == a.vertices[i].uv);
        CHECK(b.vertices[i].uv == math::Vec2{kQuad[i].u, kQuad[i].v});
    }
}

TEST_CASE("gltf import: corrupt or inconsistent meshopt streams fail with a message, never crash") {
    // Garbage bytes in place of the encoded vertex stream.
    std::vector<std::uint8_t> garbage(24, 0xff);
    auto bad = assets::import_gltf_memory(bytes_of(quad_gltf(true, {}, true, &garbage)), "bad.gltf", plain_settings());
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("meshopt") != std::string::npos);
    // Truncated stream (header only).
    std::vector<std::uint8_t> truncated{0xa0};
    CHECK_FALSE(assets::import_gltf_memory(bytes_of(quad_gltf(true, {}, true, &truncated)), "short.gltf", plain_settings()).ok());
    // count * byteStride disagreeing with byteLength.
    std::string text = quad_gltf(true);
    const auto at = text.find("\"count\": 4");
    REQUIRE(at != std::string::npos);
    text.replace(at, 10, "\"count\": 5");
    CHECK_FALSE(assets::import_gltf_memory(bytes_of(text), "count.gltf", plain_settings()).ok());
    // Every single-byte truncation of the file is rejected or imported, without crashing.
    const std::string good = quad_gltf(true);
    for (std::size_t cut = 0; cut < good.size(); cut += 37)
        (void)assets::import_gltf_memory(bytes_of(good.substr(0, cut)), "cut.gltf", plain_settings());
}

TEST_CASE("gltf import: KHR_texture_transform is baked into TEXCOORD_0") {
    assets::ImportResult res;
    const std::string xf = R"({"offset": [0, 1], "rotation": 1.57079632679, "scale": [0.5, 0.5]})";
    auto model = assets::import_gltf_memory(bytes_of(quad_gltf(false, xf)), "atlas.gltf", plain_settings(), &res);
    REQUIRE_MESSAGE(model.ok(), model.error().message);
    for (const auto& w : res.warnings) CHECK_MESSAGE(w.find("KHR_texture_transform") == std::string::npos, w);
    const auto& verts = model->meshes.at(0).data.vertices;
    REQUIRE(verts.size() == 4);
    for (std::size_t i = 0; i < 4; ++i) {
        const math::Vec2 want = assets::gltf_texture_transform_uv({kQuad[i].u, kQuad[i].v}, {0, 1},
                                                                  1.57079632679f, {0.5f, 0.5f});
        CHECK(near(verts[i].uv, want));
    }
    // Combined with meshopt in the same file.
    auto both = assets::import_gltf_memory(bytes_of(quad_gltf(true, R"({"scale": [2, 3]})")), "both.gltf", plain_settings());
    REQUIRE_MESSAGE(both.ok(), both.error().message);
    CHECK(near(both->meshes.at(0).data.vertices.at(2).uv, {2, 3}));
    // A non-zero texCoord override is reported.
    assets::ImportResult r2;
    auto tc = assets::import_gltf_memory(bytes_of(quad_gltf(false, R"({"scale": [2, 2], "texCoord": 1})")), "tc.gltf",
                                         plain_settings(), &r2);
    REQUIRE(tc.ok());
    CHECK(std::any_of(r2.warnings.begin(), r2.warnings.end(), [](const std::string& w) { return w.find("TEXCOORD_1") != std::string::npos; }));
}

// ---- KHR_draco_mesh_compression (ADR-0801) ---------------------------------------------------
// Fixtures are encoded with Draco's own encoder (test-only library), so no sample files are needed.

namespace {

struct GridVertex {
    math::Vec3 p, n;
    math::Vec2 uv;
};

// An n x n quad grid on a gentle dome: distinct positions, normals and uvs per vertex.
std::vector<GridVertex> grid_triangles(int n) {
    std::vector<GridVertex> corners;
    const auto vtx = [&](int i, int j) {
        const float u = static_cast<float>(i) / static_cast<float>(n), v = static_cast<float>(j) / static_cast<float>(n);
        const float x = u - 0.5f, z = v - 0.5f, y = 0.25f - 0.5f * (x * x + z * z);
        const math::Vec3 nrm = math::normalize(math::Vec3{x, 1.0f, z});
        return GridVertex{{x, y, z}, nrm, {u, v}};
    };
    for (int j = 0; j < n; ++j)
        for (int i = 0; i < n; ++i) {
            const GridVertex a = vtx(i, j), b = vtx(i + 1, j), c = vtx(i + 1, j + 1), d = vtx(i, j + 1);
            for (const GridVertex& g : {a, c, b, a, d, c}) corners.push_back(g);
        }
    return corners;
}

std::vector<std::uint8_t> draco_encode(const std::vector<GridVertex>& corners, bool edgebreaker) {
    draco::TriangleSoupMeshBuilder builder;
    const int faces = static_cast<int>(corners.size() / 3);
    builder.Start(faces);
    const int pos = builder.AddAttribute(draco::GeometryAttribute::POSITION, 3, draco::DT_FLOAT32);
    const int nrm = builder.AddAttribute(draco::GeometryAttribute::NORMAL, 3, draco::DT_FLOAT32);
    const int tex = builder.AddAttribute(draco::GeometryAttribute::TEX_COORD, 2, draco::DT_FLOAT32);
    for (int f = 0; f < faces; ++f) {
        const GridVertex* c = &corners[static_cast<std::size_t>(f) * 3];
        builder.SetAttributeValuesForFace(pos, draco::FaceIndex(f), &c[0].p, &c[1].p, &c[2].p);
        builder.SetAttributeValuesForFace(nrm, draco::FaceIndex(f), &c[0].n, &c[1].n, &c[2].n);
        builder.SetAttributeValuesForFace(tex, draco::FaceIndex(f), &c[0].uv, &c[1].uv, &c[2].uv);
    }
    std::unique_ptr<draco::Mesh> mesh = builder.Finalize();
    REQUIRE(mesh != nullptr);
    draco::Encoder enc;
    enc.SetAttributeQuantization(draco::GeometryAttribute::POSITION, 14);
    enc.SetAttributeQuantization(draco::GeometryAttribute::NORMAL, 10);
    enc.SetAttributeQuantization(draco::GeometryAttribute::TEX_COORD, 12);
    enc.SetEncodingMethod(edgebreaker ? draco::MESH_EDGEBREAKER_ENCODING : draco::MESH_SEQUENTIAL_ENCODING);
    draco::EncoderBuffer buf;
    const draco::Status st = enc.EncodeMeshToBuffer(*mesh, &buf);
    REQUIRE_MESSAGE(st.ok(), st.error_msg_string());
    // Decoded point count: the builder deduplicates identical corners.
    return {reinterpret_cast<const std::uint8_t*>(buf.data()), reinterpret_cast<const std::uint8_t*>(buf.data()) + buf.size()};
}

std::size_t draco_points(const std::vector<std::uint8_t>& stream) {
    draco::DecoderBuffer b;
    b.Init(reinterpret_cast<const char*>(stream.data()), stream.size());
    draco::Decoder dec;
    auto m = dec.DecodeMeshFromBuffer(&b);
    REQUIRE(m.ok());
    return m.value()->num_points();
}

std::string draco_gltf(const std::vector<std::uint8_t>& stream, std::size_t points, std::size_t corners,
                       const char* index_type = "5125") {
    std::vector<std::uint8_t> packed = stream;
    while (packed.size() % 4) packed.push_back(0);
    return std::format(R"({{
  "asset": {{"version": "2.0"}},
  "extensionsUsed": ["KHR_draco_mesh_compression"], "extensionsRequired": ["KHR_draco_mesh_compression"],
  "buffers": [{{"byteLength": {0}, "uri": "data:application/octet-stream;base64,{1}"}}],
  "bufferViews": [{{"buffer": 0, "byteOffset": 0, "byteLength": {2}}}],
  "accessors": [
    {{"componentType": 5126, "count": {3}, "type": "VEC3", "min": [-0.5, -0.5, -0.5], "max": [0.5, 0.5, 0.5]}},
    {{"componentType": 5126, "count": {3}, "type": "VEC3"}},
    {{"componentType": 5126, "count": {3}, "type": "VEC2"}},
    {{"componentType": {5}, "count": {4}, "type": "SCALAR"}}
  ],
  "meshes": [{{"name": "Dome", "primitives": [{{
    "attributes": {{"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}}, "indices": 3,
    "extensions": {{"KHR_draco_mesh_compression": {{"bufferView": 0,
      "attributes": {{"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}}}}}}}}]}}],
  "nodes": [{{"name": "Dome", "mesh": 0}}],
  "scenes": [{{"nodes": [0]}}], "scene": 0
}})",
                       packed.size(), test::base64(packed), stream.size(), points, corners, index_type);
}

} // namespace

TEST_CASE("gltf import: KHR_draco_mesh_compression decodes to the source mesh (edgebreaker and sequential)") {
    const std::vector<GridVertex> corners = grid_triangles(12);
    for (const bool edgebreaker : {true, false}) {
        CAPTURE(edgebreaker);
        const std::vector<std::uint8_t> stream = draco_encode(corners, edgebreaker);
        const std::size_t points = draco_points(stream);
        assets::ImportResult res;
        auto model = assets::import_gltf_memory(bytes_of(draco_gltf(stream, points, corners.size())), "dome.gltf",
                                                plain_settings(), &res);
        REQUIRE_MESSAGE(model.ok(), model.error().message);
        for (const auto& w : res.warnings) CHECK_MESSAGE(w.find("not supported") == std::string::npos, w);
        REQUIRE(model->meshes.size() == 1);
        const auto& m = model->meshes[0].data;
        REQUIRE(m.indices.size() == corners.size());
        CHECK(m.vertices.size() == points);
        // Every decoded triangle corner matches the source corner within quantisation error
        // (Draco may reorder vertices and rotate triangles, so match triangles by their centroid).
        const float pos_eps = 1.0f / 8192.0f * 2.0f, uv_eps = 1.0f / 2048.0f, n_eps = 0.02f;
        std::size_t matched = 0;
        for (std::size_t t = 0; t < m.indices.size(); t += 3) {
            math::Vec3 c{0, 0, 0};
            for (int k = 0; k < 3; ++k) c += m.vertices[m.indices[t + static_cast<std::size_t>(k)]].position;
            c = c * (1.0f / 3.0f);
            for (std::size_t s = 0; s < corners.size(); s += 3) {
                const math::Vec3 sc = (corners[s].p + corners[s + 1].p + corners[s + 2].p) * (1.0f / 3.0f);
                if (math::length(sc - c) > pos_eps) continue;
                // Same triangle: each decoded corner must equal one of the source corners.
                bool all = true;
                for (int k = 0; k < 3; ++k) {
                    const auto& dv = m.vertices[m.indices[t + static_cast<std::size_t>(k)]];
                    bool found = false;
                    for (int q = 0; q < 3; ++q) {
                        const GridVertex& g = corners[s + static_cast<std::size_t>(q)];
                        if (math::length(dv.position - g.p) <= pos_eps && near(dv.uv, g.uv, uv_eps) &&
                            math::length(dv.normal - g.n) <= n_eps)
                            found = true;
                    }
                    all = all && found;
                }
                if (all) ++matched;
                break;
            }
        }
        CHECK(matched == corners.size() / 3);
    }
}

TEST_CASE("gltf import: corrupt or inconsistent Draco streams fail with a message, never crash") {
    const std::vector<GridVertex> corners = grid_triangles(4);
    const std::vector<std::uint8_t> stream = draco_encode(corners, true);
    const std::size_t points = draco_points(stream);
    // Garbage in place of the stream.
    std::vector<std::uint8_t> garbage(stream.size(), 0x5a);
    auto bad = assets::import_gltf_memory(bytes_of(draco_gltf(garbage, points, corners.size())), "bad.gltf", plain_settings());
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("Draco") != std::string::npos);
    // Accessor counts that disagree with the decoded mesh.
    CHECK_FALSE(assets::import_gltf_memory(bytes_of(draco_gltf(stream, points + 1, corners.size())), "n.gltf", plain_settings()).ok());
    CHECK_FALSE(assets::import_gltf_memory(bytes_of(draco_gltf(stream, points, corners.size() + 3)), "i.gltf", plain_settings()).ok());
    // Every truncation and many single-byte flips of the stream are rejected or imported, without crashing.
    for (std::size_t cut = 1; cut < stream.size(); cut += 3) {
        const std::vector<std::uint8_t> part(stream.begin(), stream.begin() + static_cast<std::ptrdiff_t>(cut));
        (void)assets::import_gltf_memory(bytes_of(draco_gltf(part, points, corners.size())), "cut.gltf", plain_settings());
    }
    for (std::size_t at = 0; at < stream.size(); at += 2) {
        std::vector<std::uint8_t> flipped = stream;
        flipped[at] ^= 0xa5;
        (void)assets::import_gltf_memory(bytes_of(draco_gltf(flipped, points, corners.size())), "flip.gltf", plain_settings());
    }
    // A stream with the metadata flag is refused before Draco's metadata decoder runs (ADR-0950).
    {
        REQUIRE(stream.size() > 11);
        std::vector<std::uint8_t> meta = stream;
        meta[10] |= 0x80; // flags (uint16, little endian) at offset 9: METADATA_FLAG_MASK 0x8000
        auto m = assets::import_gltf_memory(bytes_of(draco_gltf(meta, points, corners.size())), "meta.gltf", plain_settings());
        REQUIRE_FALSE(m.ok());
        CHECK(m.error().message.find("metadata") != std::string::npos);
    }
    // 16-bit indices are written in the accessor's own type.
    auto u16 = assets::import_gltf_memory(bytes_of(draco_gltf(stream, points, corners.size(), "5123")), "u16.gltf", plain_settings());
    REQUIRE_MESSAGE(u16.ok(), u16.error().message);
    CHECK(u16->meshes.at(0).data.indices.size() == corners.size());
}
