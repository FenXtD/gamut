// SPDX-License-Identifier: Apache-2.0
// Accessor alignment in the glTF importer (ADR-2497). glTF 2.0 aligns every accessor to its
// component size; cgltf reads components in place, so the importer rejects files that are not
// aligned and copies a .glb that starts at an unaligned address. Found by the glTF libFuzzer
// target (tools/fuzz/libfuzzer/gltf_libfuzzer.cpp), whose seed triangle.gltf this test uses.
#include "gamut/assets/importers.hpp"
#include "gamut/core/fs.hpp"

#include "doctest.h"

#include <algorithm>
#include <cstdint>
#include <ostream>
#include <span>
#include <string>
#include <vector>

using namespace gamut;

namespace {
std::vector<std::uint8_t> seed(const char* name) {
    auto b = fs::read_binary(fs::Path(GAMUT_SOURCE_DIR) / "tools/fuzz/corpus/gltf" / name);
    REQUIRE(b.ok());
    return *b;
}
std::vector<std::uint8_t> replace(const std::vector<std::uint8_t>& in, const std::string& from, const std::string& to) {
    std::string s(in.begin(), in.end());
    const auto at = s.find(from);
    REQUIRE(at != std::string::npos);
    s.replace(at, from.size(), to);
    return {s.begin(), s.end()};
}
} // namespace

TEST_CASE("gltf import: accessors must be aligned to their components (ADR-2497)") {
    assets::ModelImportSettings settings;
    settings.import_textures = false;
    const auto good = seed("triangle.gltf");
    REQUIRE(assets::import_gltf_memory(good, "triangle.gltf", settings).ok());
    // The 16-bit index accessor moved one byte into a longer view: in bounds, but misaligned.
    auto bad = replace(good, "\"byteOffset\":96,\"byteLength\":6", "\"byteOffset\":96,\"byteLength\":8");
    bad = replace(bad, "\"componentType\":5123,\"count\":3,\"type\":\"SCALAR\"",
                  "\"componentType\":5123,\"count\":3,\"type\":\"SCALAR\",\"byteOffset\":1");
    auto r = assets::import_gltf_memory(bad, "triangle.gltf", settings);
    REQUIRE_FALSE(r.ok());
    CHECK(r.error().message.find("aligned") != std::string::npos);
    // A float accessor with a stride that is not a multiple of 4.
    auto stride = replace(good, "\"byteOffset\":0,\"byteLength\":36", "\"byteOffset\":0,\"byteLength\":36,\"byteStride\":13");
    stride = replace(stride, "\"count\":3,\"type\":\"VEC3\",\"min\"", "\"count\":2,\"type\":\"VEC3\",\"min\"");
    CHECK_FALSE(assets::import_gltf_memory(stride, "triangle.gltf", settings).ok());
}

TEST_CASE("gltf import: a .glb at an unaligned address imports like an aligned one (ADR-2497)") {
    assets::ModelImportSettings settings;
    settings.import_textures = false;
    for (const char* name : {"triangle.glb", "robot.glb"}) {
        CAPTURE(name);
        const auto glb = seed(name);
        const auto ref = assets::import_gltf_memory(glb, name, settings);
        REQUIRE(ref.ok());
        std::vector<std::uint8_t> shifted(glb.size() + 3);
        std::copy(glb.begin(), glb.end(), shifted.begin() + 3);
        const auto moved = assets::import_gltf_memory(std::span<const std::uint8_t>(shifted.data() + 3, glb.size()), name, settings);
        REQUIRE(moved.ok());
        REQUIRE(moved->meshes.size() == ref->meshes.size());
        for (std::size_t i = 0; i < ref->meshes.size(); ++i) CHECK(moved->meshes[i].data.indices == ref->meshes[i].data.indices);
    }
}

TEST_CASE("gltf import: a data URI buffer cannot declare more bytes than it holds (ADR-2497)") {
    // The glTF libFuzzer target grew the seed's byteLength to 10^96; cgltf allocated the declared
    // size (saturated to 8 EiB) before decoding the base64 payload.
    assets::ModelImportSettings settings;
    settings.import_textures = false;
    const auto good = seed("triangle.gltf");
    for (const char* length : {"4096", "1000000", "18446744073709551615", "999999999999999999999999999999999999999999"}) {
        CAPTURE(length);
        const auto bad = replace(good, "\"byteLength\":104,\"uri\"", std::string("\"byteLength\":") + length + ",\"uri\"");
        const auto r = assets::import_gltf_memory(bad, "triangle.gltf", settings);
        REQUIRE_FALSE(r.ok());
    }
    // The seed's own byteLength, which its payload holds, still imports.
    CHECK(assets::import_gltf_memory(good, "triangle.gltf", settings).ok());
}
