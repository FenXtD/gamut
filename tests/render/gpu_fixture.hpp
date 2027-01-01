// SPDX-License-Identifier: Apache-2.0
// Process-wide headless GPU for tests. Tests skip (with a message) when no device exists,
// unless GAMUT_REQUIRE_GPU=1, in which case they fail so CI cannot silently skip coverage.
#pragma once
#include "doctest.h"
#include "gamut/core/fs.hpp"
#include "gamut/platform/platform.hpp"
#include "gamut/render/gpu_context.hpp"
#include "gamut/rhi/rhi.hpp"

#include <cstdlib>
#include <memory>
#include <ostream>

namespace gamut::test {

struct Gpu {
    std::unique_ptr<platform::Platform> platform;
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<render::GpuContext> ctx;
    std::string failure;
};

Gpu& gpu();
bool gpu_required();
// Writes an RGBA8 readback to <build>/test_output/<name>.png for visual inspection.
void save_output(const char* name, std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& rgba);
// RGBA8 colour target that can be read back.
rhi::TextureHandle make_target(std::uint32_t w, std::uint32_t h, rhi::Format f = rhi::Format::RGBA8_UNORM);
std::uint32_t pixel(const std::vector<std::uint8_t>& rgba, std::uint32_t w, std::uint32_t x, std::uint32_t y);
inline std::uint8_t channel(std::uint32_t px, int c) { return static_cast<std::uint8_t>((px >> (c * 8)) & 0xff); }

} // namespace gamut::test

#define GAMUT_REQUIRE_GPU_OR_SKIP()                                                                 \
    do {                                                                                           \
        if (!::gamut::test::gpu().ctx) {                                                          \
            if (::gamut::test::gpu_required()) FAIL("GPU required but unavailable: " << ::gamut::test::gpu().failure); \
            MESSAGE("skipping GPU test: " << ::gamut::test::gpu().failure);                       \
            return;                                                                                \
        }                                                                                          \
    } while (0)

// Tests of compute-shader features (GPU particles, occlusion culling, volumetric fog, compute
// passes). A device without compute (OpenGL ES, ADR-0144) turns those features off, so the tests
// skip there; GAMUT_GPU_DRIVER=gles runs the rest of the suite on GLES.
#define GAMUT_REQUIRE_COMPUTE_OR_SKIP()                                                           \
    do {                                                                                           \
        GAMUT_REQUIRE_GPU_OR_SKIP();                                                              \
        if (!::gamut::test::gpu().device->capabilities().compute) {                               \
            MESSAGE("skipping compute test: the device has no compute shaders");                   \
            return;                                                                                \
        }                                                                                          \
    } while (0)
