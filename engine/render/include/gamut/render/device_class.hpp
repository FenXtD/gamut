// SPDX-License-Identifier: Apache-2.0
// Device-class quality selection (ADR-0127): picks a starting quality tier from what the player
// can see about the device (GPU name, phone or not, RAM, compute support), the way Unity's
// Android quality presets and Unreal's device profiles do, so `rendering.quality = "auto"` runs
// at Low on an entry-level Mali and at High on a flagship Adreno without per-game tuning.
#pragma once

#include "gamut/render/scene_renderer.hpp"

#include <cstdint>
#include <string>

namespace gamut::render {

struct DeviceProfile {
    std::string gpu;            // rhi::DeviceCapabilities::driver_name, e.g. "vulkan (Mali-G52 MC2, ...)"
    bool mobile{false};         // Android or iOS
    std::uint32_t ram_mb{0};    // system RAM; 0 = unknown
    bool compute{true};         // compute pipelines (SSAO, occlusion culling, GPU particles)
    std::uint32_t cpu_cores{0}; // logical CPU cores; 0 = unknown (ADR-1526: 2 or fewer cap desktops at Medium)
};

// The GPU families the classifier knows. Unknown keeps the platform default.
// AmdIntegrated (ADR-1526) is a Ryzen APU or handheld (Steam Deck) GPU; Desktop covers discrete
// NVIDIA, AMD and Intel Arc cards, whose entry-level parts are also rated.
enum class GpuFamily : std::uint8_t { Unknown, Software, Mali, Adreno, PowerVr, Xclipse, Apple, IntelIntegrated, Desktop, AmdIntegrated };

struct DeviceClass {
    QualityTier tier{QualityTier::High};
    GpuFamily family{GpuFamily::Unknown};
    std::string reason; // one line for logs and `gamut run`, e.g. "Mali-G52: entry-level GPU"
};

// `fallback` is used when nothing about the device says otherwise (the project's phone or desktop
// tier). RAM and missing compute only ever lower the result.
[[nodiscard]] DeviceClass classify_device(const DeviceProfile& device, QualityTier fallback);

// Multisample count for a tier's preset `samples` on this device (ADR-1530). Low's 4x MSAA
// (ADR-0152) resolves in tile memory on phones but costs shared memory bandwidth on desktop
// integrated GPUs, so Intel and AMD integrated GPUs get at most 2x; everything else keeps `samples`.
[[nodiscard]] std::uint32_t device_msaa_samples(const DeviceProfile& device, QualityTier tier, std::uint32_t samples);

// Asset residency defaults for `rendering.asset_budget_mb = -1` ("auto", ADR-0302). Phones share
// one pool of RAM between the OS, the game's CPU heap and the GPU, and the OS kills a game that
// grows too far, so on mobile the budget is a sixth of system RAM (256 MB to 1536 MB, in 64 MB
// steps; 512 MB when RAM is unknown; three quarters of that at the Low tier) and texture mip
// streaming is on. Desktop Intel and AMD integrated GPUs share system RAM too (ADR-1527): a quarter
// of RAM (512 MB to 3072 MB; 1024 MB when unknown; three quarters at Low) with streaming on. Other
// desktop GPUs stay unlimited and streaming stays as the project says.
struct ResidencyPolicy {
    std::uint32_t budget_mb{0}; // 0 = unlimited
    bool mip_streaming{false};
    std::string reason;
};
[[nodiscard]] ResidencyPolicy residency_policy(const DeviceProfile& device, QualityTier tier);

} // namespace gamut::render
