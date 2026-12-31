// SPDX-License-Identifier: Apache-2.0
// Coverage-guided fuzzing (libFuzzer, ADR-2497) of the glTF importer: assets::import_gltf_memory
// over .gltf JSON with embedded buffers and over .glb, with cgltf and engine/assets/src/importers.cpp
// instrumented. Built and run by tools/fuzz/libfuzzer.sh; the stored corpus is
// tools/fuzz/corpus/gltf. Import settings come from a hash of the input, so one input always runs
// the same way and a reproducer replays exactly.
#include "gamut/assets/importers.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <span>

using namespace gamut;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    std::uint32_t h = 2166136261u;
    for (std::size_t i = 0; i < size; ++i) h = (h ^ data[i]) * 16777619u;
    assets::ModelImportSettings s;
    s.generate_tangents = (h & 1) != 0;
    s.import_textures = (h & 2) != 0;
    s.max_texture_size = 256;
    s.optimize_meshes = (h & 4) != 0;
    s.lods = (h >> 3) % 2;
    s.keyframe_reduction = (h & 32) != 0;
    if ((h >> 6) % 7 == 0) s.blend_as = "alpha_test";
    if ((h >> 9) % 11 == 0) s.scale = 1e30f;
    // The glTF magic decides .glb; anything else is read as JSON (the name only labels messages).
    const bool glb = size >= 4 && data[0] == 'g' && data[1] == 'l' && data[2] == 'T' && data[3] == 'F';
    assets::ImportResult report;
    auto model = assets::import_gltf_memory(std::span<const std::uint8_t>(data, size), glb ? "fuzz.glb" : "fuzz.gltf", s,
                                            &report);
    // GAMUT_FUZZ_VERBOSE=1 prints the outcome, to check that the seed inputs import.
    static const bool verbose = std::getenv("GAMUT_FUZZ_VERBOSE") != nullptr;
    if (verbose)
        std::fprintf(stderr, "gltf_libfuzzer: %s\n",
                     model ? std::format("{} meshes", model->meshes.size()).c_str() : model.error().message.c_str());
    if (model) {
        volatile std::size_t n = model->meshes.size();
        (void)n;
    }
    return 0;
}
