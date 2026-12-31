// SPDX-License-Identifier: Apache-2.0
// SDL_GPU implementation of the Gamut RHI.
#include "gamut/rhi/rhi.hpp"

#include "rhi_gles.hpp"
#include "rhi_slotmap.hpp"

#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/platform/platform.hpp"

#include <SDL3/SDL.h>
#if defined(GAMUT_HAS_OPENXR) && defined(SDL_PROP_GPU_DEVICE_CREATE_XR_ENABLE_BOOLEAN)
#include <openxr/openxr.h> // before SDL_openxr.h, which then uses the real OpenXR types
#include <SDL3/SDL_openxr.h>
#define GAMUT_RHI_OPENXR 1
#else
#define GAMUT_RHI_OPENXR 0
#endif

// GPU pass timestamps arrived with SDL 3.6 (preview 3.5.2, ADR-0500).
#if SDL_VERSION_ATLEAST(3, 5, 2)
#define GAMUT_SDL_GPU_TIMESTAMPS 1
#else
#define GAMUT_SDL_GPU_TIMESTAMPS 0
#endif

#include <algorithm>
#include <bit>
#include <array>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <future>
#include <type_traits>
#include <map>
#include <unordered_map>

namespace gamut::rhi {

const char* to_string(Backend b) noexcept {
    switch (b) {
    case Backend::Vulkan: return "vulkan";
    case Backend::Metal: return "metal";
    case Backend::D3D12: return "direct3d12";
    case Backend::GLES: return "gles";
    default: return "unknown";
    }
}

bool is_depth(Format f) noexcept { return f == Format::D16_UNORM || f == Format::D24_UNORM_S8 || f == Format::D32_FLOAT; }

std::uint32_t bytes_per_pixel(Format f) noexcept {
    switch (f) {
    case Format::R8_UNORM: return 1;
    case Format::RG8_UNORM:
    case Format::R16_FLOAT:
    case Format::D16_UNORM: return 2;
    case Format::RGBA8_UNORM:
    case Format::RGBA8_SRGB:
    case Format::BGRA8_UNORM:
    case Format::BGRA8_SRGB:
    case Format::R32_FLOAT:
    case Format::RG16_FLOAT:
    case Format::RGB10A2_UNORM:
    case Format::R11G11B10_FLOAT:
    case Format::D24_UNORM_S8:
    case Format::D32_FLOAT: return 4;
    case Format::RGBA16_FLOAT: return 8;
    default: return 0;
    }
}

FormatBlock format_block(Format f) noexcept {
    switch (f) {
    case Format::BC1_RGBA_SRGB:
    case Format::BC1_RGBA_UNORM: return {4, 4, 8};
    case Format::BC3_RGBA_SRGB:
    case Format::BC3_RGBA_UNORM:
    case Format::BC7_RGBA_SRGB:
    case Format::BC7_RGBA_UNORM:
    case Format::ASTC_4x4_UNORM:
    case Format::ASTC_4x4_SRGB: return {4, 4, 16};
    case Format::ASTC_6x6_UNORM:
    case Format::ASTC_6x6_SRGB: return {6, 6, 16};
    default: return {1, 1, bytes_per_pixel(f)};
    }
}

bool is_compressed(Format f) noexcept { return format_block(f).width > 1; }

bool is_srgb(Format f) noexcept {
    switch (f) {
    case Format::RGBA8_SRGB:
    case Format::BGRA8_SRGB:
    case Format::BC1_RGBA_SRGB:
    case Format::BC3_RGBA_SRGB:
    case Format::BC7_RGBA_SRGB:
    case Format::ASTC_4x4_SRGB:
    case Format::ASTC_6x6_SRGB: return true;
    default: return false;
    }
}

std::uint64_t mip_size_bytes(Format f, std::uint32_t width, std::uint32_t height) noexcept {
    const FormatBlock b = format_block(f);
    const std::uint64_t bx = (std::uint64_t{width} + b.width - 1) / b.width, by = (std::uint64_t{height} + b.height - 1) / b.height;
    return bx * by * b.bytes;
}

namespace {
using detail::SlotMap;

SDL_GPUTextureFormat to_sdl(Format f) {
    switch (f) {
    case Format::RGBA8_UNORM: return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    case Format::RGBA8_SRGB: return SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB;
    case Format::BGRA8_UNORM: return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    case Format::BGRA8_SRGB: return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB;
    case Format::R8_UNORM: return SDL_GPU_TEXTUREFORMAT_R8_UNORM;
    case Format::RG8_UNORM: return SDL_GPU_TEXTUREFORMAT_R8G8_UNORM;
    case Format::RGBA16_FLOAT: return SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    case Format::R16_FLOAT: return SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
    case Format::R32_FLOAT: return SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
    case Format::RG16_FLOAT: return SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT;
    case Format::RGB10A2_UNORM: return SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM;
    case Format::R11G11B10_FLOAT: return SDL_GPU_TEXTUREFORMAT_R11G11B10_UFLOAT;
    case Format::D16_UNORM: return SDL_GPU_TEXTUREFORMAT_D16_UNORM;
    case Format::D24_UNORM_S8: return SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    case Format::D32_FLOAT: return SDL_GPU_TEXTUREFORMAT_D32_FLOAT;
    case Format::BC1_RGBA_SRGB: return SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM_SRGB;
    case Format::BC3_RGBA_SRGB: return SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM_SRGB;
    case Format::BC7_RGBA_SRGB: return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM_SRGB;
    case Format::BC1_RGBA_UNORM: return SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM;
    case Format::BC3_RGBA_UNORM: return SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
    case Format::BC7_RGBA_UNORM: return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM;
    case Format::ASTC_4x4_UNORM: return SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM;
    case Format::ASTC_4x4_SRGB: return SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB;
    case Format::ASTC_6x6_UNORM: return SDL_GPU_TEXTUREFORMAT_ASTC_6x6_UNORM;
    case Format::ASTC_6x6_SRGB: return SDL_GPU_TEXTUREFORMAT_ASTC_6x6_UNORM_SRGB;
    default: return SDL_GPU_TEXTUREFORMAT_INVALID;
    }
}

Format from_sdl(SDL_GPUTextureFormat f) {
    switch (f) {
    case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM: return Format::RGBA8_UNORM;
    case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB: return Format::RGBA8_SRGB;
    case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM: return Format::BGRA8_UNORM;
    case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB: return Format::BGRA8_SRGB;
    case SDL_GPU_TEXTUREFORMAT_R10G10B10A2_UNORM: return Format::RGB10A2_UNORM;
    case SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT: return Format::RGBA16_FLOAT;
    default: return Format::Invalid;
    }
}

SDL_GPUTextureUsageFlags to_sdl_usage(std::uint32_t u) {
    SDL_GPUTextureUsageFlags f = 0;
    if (u & TextureUsageSampled) f |= SDL_GPU_TEXTUREUSAGE_SAMPLER;
    if (u & TextureUsageColorTarget) f |= SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    if (u & TextureUsageDepthTarget) f |= SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    if (u & TextureUsageStorageRead) f |= SDL_GPU_TEXTUREUSAGE_GRAPHICS_STORAGE_READ;
    if (u & TextureUsageStorageWrite) f |= SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    return f;
}

SDL_GPUSampleCount to_sdl_samples(std::uint32_t n) {
    switch (n) {
    case 2: return SDL_GPU_SAMPLECOUNT_2;
    case 4: return SDL_GPU_SAMPLECOUNT_4;
    case 8: return SDL_GPU_SAMPLECOUNT_8;
    default: return SDL_GPU_SAMPLECOUNT_1;
    }
}

SDL_GPUCompareOp to_sdl(CompareOp c) {
    switch (c) {
    case CompareOp::Never: return SDL_GPU_COMPAREOP_NEVER;
    case CompareOp::Less: return SDL_GPU_COMPAREOP_LESS;
    case CompareOp::Equal: return SDL_GPU_COMPAREOP_EQUAL;
    case CompareOp::LessEqual: return SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
    case CompareOp::Greater: return SDL_GPU_COMPAREOP_GREATER;
    case CompareOp::NotEqual: return SDL_GPU_COMPAREOP_NOT_EQUAL;
    case CompareOp::GreaterEqual: return SDL_GPU_COMPAREOP_GREATER_OR_EQUAL;
    case CompareOp::Always: return SDL_GPU_COMPAREOP_ALWAYS;
    }
    return SDL_GPU_COMPAREOP_ALWAYS;
}

SDL_GPUVertexElementFormat to_sdl(VertexFormat f) {
    switch (f) {
    case VertexFormat::Float: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT;
    case VertexFormat::Float2: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
    case VertexFormat::Float3: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3;
    case VertexFormat::Float4: return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
    case VertexFormat::UByte4Norm: return SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM;
    case VertexFormat::UShort2Norm: return SDL_GPU_VERTEXELEMENTFORMAT_USHORT2_NORM;
    case VertexFormat::Int4: return SDL_GPU_VERTEXELEMENTFORMAT_INT4;
    case VertexFormat::UInt: return SDL_GPU_VERTEXELEMENTFORMAT_UINT;
    case VertexFormat::UShort4: return SDL_GPU_VERTEXELEMENTFORMAT_USHORT4;
    }
    return SDL_GPU_VERTEXELEMENTFORMAT_FLOAT;
}

SDL_GPUColorTargetBlendState to_sdl(BlendMode m) {
    SDL_GPUColorTargetBlendState b{};
    b.color_write_mask = SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A;
    b.enable_color_write_mask = true;
    b.color_blend_op = SDL_GPU_BLENDOP_ADD;
    b.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    switch (m) {
    case BlendMode::Opaque: b.enable_blend = false; break;
    case BlendMode::Alpha:
        b.enable_blend = true;
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        break;
    case BlendMode::PremultipliedAlpha:
        b.enable_blend = true;
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        break;
    case BlendMode::Additive:
        b.enable_blend = true;
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        break;
    case BlendMode::Multiply:
        b.enable_blend = true;
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_DST_COLOR;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        break;
    }
    return b;
}

SDL_GPUSamplerAddressMode to_sdl(AddressMode a) {
    switch (a) {
    case AddressMode::Repeat: return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    case AddressMode::ClampToEdge: return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    case AddressMode::MirroredRepeat: return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT;
    }
    return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
}


struct TextureEntry {
    SDL_GPUTexture* tex{nullptr};
    TextureDesc desc;
    bool external{false};
    std::uint64_t bytes{0};
};
struct BufferEntry {
    SDL_GPUBuffer* buf{nullptr};
    std::uint32_t size{0};
};
struct PipelineEntry {
    SDL_GPUGraphicsPipeline* pipe{nullptr};
};

std::uint64_t texture_bytes(const TextureDesc& d) {
    std::uint64_t total = 0;
    std::uint32_t w = d.width, h = d.height;
    for (std::uint32_t m = 0; m < d.mip_levels; ++m) {
        total += format_block(d.format).bytes ? mip_size_bytes(d.format, w, h) : std::uint64_t{w} * h;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    const std::uint64_t layers = d.type == TextureType::Cube ? 6 : d.depth_or_layers;
    return total * layers * d.sample_count;
}

} // namespace

struct Device::Impl {
    SlotMap<TextureEntry> textures;
    SlotMap<BufferEntry> buffers;
    SlotMap<SDL_GPUSampler*> samplers;
    SlotMap<SDL_GPUShader*> shaders;
    SlotMap<PipelineEntry> pipelines;
    SlotMap<SDL_GPUComputePipeline*> compute_pipelines;
    // ADR-1653: pipelines building on worker threads, by ticket. `ready` holds results of builds
    // that finished early (OpenGL ES, synchronous fallback, or a wait before a shader destroy).
    struct PipelineBuild {
        std::future<std::pair<SDL_GPUGraphicsPipeline*, std::string>> job; // pipeline, or nullptr and the SDL error
        std::string name;
    };
    std::map<std::uint64_t, PipelineBuild> builds;
    std::map<std::uint64_t, Result<PipelineHandle>> ready;
    std::uint64_t next_build{1};
    std::vector<TextureHandle> transient;
    SDL_GPUTransferBuffer* upload{nullptr};
    std::uint32_t upload_size{0};
    SDL_GPUShaderFormat formats{0};
    std::vector<SDL_Window*> windows;
    // Headless swapchain (GAMUT_HEADLESS_GPU=1): GPU hosts whose driver cannot present to a
    // window surface (cloud T4s without nvidia-modeset) render into an internal colour target
    // per window instead; presentation is a no-op and captures read the player frame as usual.
    struct HeadlessTarget {
        SDL_Window* window{nullptr};
        SDL_GPUTexture* tex{nullptr};
        std::uint32_t w{0}, h{0};
    };
    bool headless{false};
    std::vector<HeadlessTarget> headless_targets;
    std::unique_ptr<GlesBackend> gl; // set when the device runs on OpenGL ES (ADR-0144)
    // Fences of recent asynchronous submits, oldest first (ADR-0249). Headless rendering has no
    // swapchain to pace it, so without a bound the CPU can queue any number of command buffers,
    // and SDL_GPU gives each live command buffer its own descriptor-set cache that grows to the
    // heaviest frame it records and is never trimmed.
    // GPU pass timing (ADR-0500): each timed command buffer owns a block with a query buffer
    // (begin/end timestamp per pass) and a download buffer; the block rides with its submit's
    // fence and is read back once the fence signals, then returns to the pool.
    struct TimingBlock {
        SDL_GPUBuffer* query{nullptr};
        SDL_GPUTransferBuffer* download{nullptr};
        std::vector<std::string> labels;
        std::uint64_t frame{0};
    };
    struct Submitted {
        SDL_GPUFence* fence{nullptr};
        TimingBlock* timing{nullptr};
    };
    std::deque<Submitted> in_flight;
    std::vector<std::unique_ptr<TimingBlock>> timing_blocks; // every block (ownership)
    std::vector<TimingBlock*> timing_free;
    std::vector<GpuPassTiming> timing_results;
    // Per-draw capture (ADR-1156): the bound state of the current render pass and the records.
    struct DrawCaptureState {
        DrawCaptureDesc desc;
        DrawCapture out;
        std::string label{"pass"};
        std::uint32_t label_draws{0};
        std::uint32_t render_passes{0};
        std::string pipeline;
        bool viewport_set{false}, scissor_set{false};
        Viewport viewport;
        Rect scissor;
        std::uint32_t vertex_slots{0}; // bit per bound slot
        bool index_buffer{false};
        IndexType index_type{IndexType::U16};
        std::vector<DrawTextureBinding> textures;
        void begin_pass() {
            pipeline.clear();
            viewport_set = scissor_set = false;
            vertex_slots = 0;
            index_buffer = false;
            textures.clear();
        }
        // Records a draw; false when step-through drops it.
        bool draw(DrawKind kind, std::uint32_t count, std::uint32_t instances, std::uint32_t first, std::int32_t vertex_offset,
                  std::uint32_t indirect) {
            const std::uint32_t index = label_draws++;
            const bool skip = !desc.stop_pass.empty() && label == desc.stop_pass && index > desc.stop_after;
            if (skip) ++out.skipped;
            if (out.draws.size() >= desc.max_records) {
                ++out.dropped;
                return !skip;
            }
            DrawRecord r;
            r.pass = label;
            r.render_pass = render_passes == 0 ? 0 : render_passes - 1;
            r.index = index;
            r.pipeline = pipeline;
            r.kind = kind;
            r.count = count;
            r.instances = instances;
            r.first = first;
            r.vertex_offset = vertex_offset;
            r.indirect_draws = indirect;
            r.viewport_set = viewport_set;
            r.viewport = viewport;
            r.scissor_set = scissor_set;
            r.scissor = scissor;
            r.vertex_buffers = static_cast<std::uint32_t>(std::popcount(vertex_slots));
            r.index_buffer = index_buffer;
            r.index_type = index_type;
            r.textures = textures;
            r.skipped = skip;
            out.draws.push_back(std::move(r));
            return !skip;
        }
    };
    std::unique_ptr<DrawCaptureState> capture;
    std::unordered_map<std::uint64_t, std::string> pipeline_names; // for capture records
    static std::uint64_t key(PipelineHandle h) noexcept { return (std::uint64_t{h.generation} << 32) | h.index; }
    bool timing{false};
    float ns_per_tick{0}; // SDL_GetGPUTimestampFrequency: 0 when timestamps are unsupported
    std::uint64_t* timed_passes{nullptr};

    static constexpr std::size_t kMaxTimingResults = 4096;
    // Reads a finished block's timestamps into timing_results and returns it to the pool.
    void resolve_timing(SDL_GPUDevice* dev, TimingBlock* b) {
        if (!b) return;
        if (!b->labels.empty()) {
            if (auto* ts = static_cast<const std::uint64_t*>(SDL_MapGPUTransferBuffer(dev, b->download, false))) {
                for (std::size_t i = 0; i < b->labels.size(); ++i) {
                    const std::uint64_t begin = ts[i * 2], end = ts[i * 2 + 1];
                    // Drivers may write 0 (SDL documents this); such passes are dropped.
                    if (begin == 0 || end < begin) continue;
                    const double ms = static_cast<double>(end - begin) * static_cast<double>(ns_per_tick) / 1.0e6;
                    timing_results.push_back({std::move(b->labels[i]), ms, b->frame});
                    if (timed_passes) ++*timed_passes;
                }
                SDL_UnmapGPUTransferBuffer(dev, b->download);
            }
            if (timing_results.size() > kMaxTimingResults)
                timing_results.erase(timing_results.begin(),
                                     timing_results.begin() + static_cast<std::ptrdiff_t>(timing_results.size() - kMaxTimingResults));
        }
        b->labels.clear();
        timing_free.push_back(b);
    }
    // Resolves submits whose fences have signalled, oldest first, without waiting.
    void poll_in_flight(SDL_GPUDevice* dev) {
        while (!in_flight.empty() && SDL_QueryGPUFence(dev, in_flight.front().fence)) {
            resolve_timing(dev, in_flight.front().timing);
            SDL_ReleaseGPUFence(dev, in_flight.front().fence);
            in_flight.pop_front();
        }
    }
    // Callers have waited for the GPU to go idle, so every fence has signalled.
    void release_in_flight(SDL_GPUDevice* dev) {
        for (const Submitted& s : in_flight) {
            resolve_timing(dev, s.timing);
            SDL_ReleaseGPUFence(dev, s.fence);
        }
        in_flight.clear();
    }
    void release_timing_blocks(SDL_GPUDevice* dev) {
        for (auto& b : timing_blocks) {
            if (b->query) SDL_ReleaseGPUBuffer(dev, b->query);
            if (b->download) SDL_ReleaseGPUTransferBuffer(dev, b->download);
        }
        timing_blocks.clear();
        timing_free.clear();
    }
    TimingBlock* acquire_timing_block(SDL_GPUDevice* dev) {
        if (!timing_free.empty()) {
            TimingBlock* b = timing_free.back();
            timing_free.pop_back();
            return b;
        }
        constexpr Uint32 size = kMaxTimedPassesPerCommandBuffer * 16;
#if GAMUT_SDL_GPU_TIMESTAMPS
        SDL_GPUBufferCreateInfo bi{};
        bi.usage = SDL_GPU_BUFFERUSAGE_QUERY;
        bi.size = size;
        SDL_GPUBuffer* q = SDL_CreateGPUBuffer(dev, &bi);
#else
        SDL_GPUBuffer* q = nullptr;
#endif
        SDL_GPUTransferBufferCreateInfo ti{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, size, 0};
        SDL_GPUTransferBuffer* t = q ? SDL_CreateGPUTransferBuffer(dev, &ti) : nullptr;
        if (!q || !t) {
            GAMUT_LOG_WARN("rhi", "GPU timing disabled: query buffer creation failed ({})", SDL_GetError());
            if (q) SDL_ReleaseGPUBuffer(dev, q);
            timing = false;
            return nullptr;
        }
        auto b = std::make_unique<TimingBlock>();
        b->query = q;
        b->download = t;
        b->labels.reserve(16);
        timing_blocks.push_back(std::move(b));
        return timing_blocks.back().get();
    }
};

namespace {

bool wants_gles(const DeviceDesc& desc) {
#if defined(__EMSCRIPTEN__)
    (void)desc;
    return true; // ADR-0902: browsers have WebGL 2 (OpenGL ES 3.0) only
#else
    if (desc.preferred_driver == "gles") return true;
    const char* env = SDL_getenv("GAMUT_GPU_DRIVER");
    return desc.preferred_driver.empty() && env && std::string_view(env) == "gles";
#endif
}

} // namespace

Result<std::unique_ptr<Device>> Device::create(const DeviceDesc& desc) {
    // OpenXR swapchains come from SDL_GPU: an XR device is never OpenGL ES (ADR-2421).
    if (desc.xr.enable && wants_gles(desc)) return make_error(ErrorCode::Unsupported, "OpenXR is not available on the OpenGL ES backend");
    if (wants_gles(desc)) {
        auto device = std::unique_ptr<Device>(new Device());
        device->impl_ = std::make_unique<Impl>();
        auto gl = GlesBackend::create(*device, desc, device->caps_);
        if (!gl) return gl.error();
        device->impl_->gl = std::move(gl).value();
        device->device_ = device->impl_->gl->context();
        return device;
    }
    if (desc.gles_fallback && !desc.xr.enable) {
        // ADR-0144 phase 3: try the SDL_GPU backends first, then OpenGL ES 3.0.
        DeviceDesc native = desc;
        native.gles_fallback = false;
        auto device = create(native);
        if (device) return device;
        DeviceDesc gles = native;
        gles.preferred_driver = "gles";
        auto fallback = create(gles);
        if (!fallback)
            return make_error(ErrorCode::DeviceError, std::format("{}; OpenGL ES fallback failed: {}", device.error().message, fallback.error().message));
        GAMUT_LOG_WARN("rhi", "{}; running on OpenGL ES 3.0 without compute", device.error().message);
        return fallback;
    }
    // DXIL (ADR-0466) is offered only when Direct3D 12 is asked for (preferred_driver or the
    // SDL_GPU_DRIVER hint) or, with GAMUT_GPU_D3D12_FALLBACK=1, when no Vulkan/Metal device exists: SDL tries D3D12 before Vulkan,
    // so offering DXIL unconditionally would silently move every Windows user off the
    // validated Vulkan path.
    // GAMUT_GPU_DRIVER names the SDL_GPU driver ("vulkan", "direct3d12", "metal") like it
    // already selects "gles" above.
    std::string driver_name = desc.preferred_driver;
    if (const char* env = SDL_getenv("GAMUT_GPU_DRIVER"); driver_name.empty() && env && *env) driver_name = env;
    const char* driver_hint = SDL_getenv("SDL_GPU_DRIVER");
    const bool want_d3d12 = driver_name == "direct3d12" || (driver_name.empty() && driver_hint && std::string_view(driver_hint) == "direct3d12");
    SDL_GPUShaderFormat formats = SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_MSL;
    bool dxil = want_d3d12;
    // Optional Vulkan features are relaxed for Android coverage. Gamut shaders never write
    // gl_ClipDistance or draw indirect with a first instance, and no pipeline uses depth clamping by
    // default, so those are always off: Mali-G52-class drivers lack depthClamp and shaderClipDistance,
    // and SDL refuses such devices outright while the features are requested. Anisotropic filtering
    // is wanted when present, so creation is retried without it before giving up.
    // Explicit FP16 (ADR-0137): SDL_GPU only enables optional Vulkan 1.2 features through
    // SDL_GPUVulkanOptions, and refuses devices without a requested feature, so creation is tried
    // with shaderFloat16 first and retried without it. The feature struct is declared here with
    // the layout of VkPhysicalDeviceVulkan12Features (sType 51, 47 VkBool32 members, shaderFloat16
    // the 8th) so the RHI does not need the Vulkan headers.
    struct Vulkan12Features {
        std::uint32_t s_type{51}; // VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES
        void* next{nullptr};
        std::uint32_t features[47]{};
    };
    // OpenXR (ADR-2421): SDL creates the XrInstance and the graphics device together and hands the
    // instance back through these.
#if GAMUT_RHI_OPENXR
    XrInstance xr_instance = XR_NULL_HANDLE;
    XrSystemId xr_system = XR_NULL_SYSTEM_ID;
    std::vector<const char*> xr_extensions;
    for (const auto& e : desc.xr.extensions) xr_extensions.push_back(e.c_str());
#else
    if (desc.xr.enable)
        return make_error(ErrorCode::Unsupported, "OpenXR needs SDL 3.6: configure with -DGAMUT_SDL_PREVIEW=ON");
#endif
    const auto try_create = [&](bool anisotropy, bool fp16) {
        SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, desc.debug);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_PREFERLOWPOWER_BOOLEAN, desc.low_power);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_MSL_BOOLEAN, true);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_DXIL_BOOLEAN, dxil);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_CLIP_DISTANCE_BOOLEAN, false);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN, false);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN, false);
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_ANISOTROPY_BOOLEAN, anisotropy);
#ifdef SDL_PROP_GPU_DEVICE_CREATE_FEATURE_VERTEX_STAGE_STORAGE_WRITE_BOOLEAN
        // SDL 3.6 requests vertexPipelineStoresAndAtomics by default; the RHI never binds
        // read-write storage in vertex shaders, and older Android GPUs lack it.
        SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_FEATURE_VERTEX_STAGE_STORAGE_WRITE_BOOLEAN, false);
#endif
        if (!driver_name.empty()) SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, driver_name.c_str());
#if GAMUT_RHI_OPENXR
        if (desc.xr.enable) {
            SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_XR_ENABLE_BOOLEAN, true);
            SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_XR_INSTANCE_POINTER, &xr_instance);
            SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_XR_SYSTEM_ID_POINTER, &xr_system);
            SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_XR_APPLICATION_NAME_STRING, desc.xr.application_name.c_str());
            SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_XR_ENGINE_NAME_STRING, "Gamut");
            if (!xr_extensions.empty()) {
                SDL_SetNumberProperty(props, SDL_PROP_GPU_DEVICE_CREATE_XR_EXTENSION_COUNT_NUMBER, static_cast<Sint64>(xr_extensions.size()));
                SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_XR_EXTENSION_NAMES_POINTER, xr_extensions.data());
            }
        }
#endif
#ifdef SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER
        Vulkan12Features vk12;
        SDL_GPUVulkanOptions vk{};
        if (fp16) {
            vk12.features[7] = 1; // shaderFloat16
            vk.vulkan_api_version = (1u << 22) | (2u << 12); // VK_MAKE_API_VERSION(0, 1, 2, 0)
            vk.feature_list = &vk12;
            SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER, &vk);
        }
#else
        (void)fp16;
#endif
        SDL_GPUDevice* d = SDL_CreateGPUDeviceWithProperties(props);
        SDL_DestroyProperties(props);
        return d;
    };
    const char* no_fp16 = SDL_getenv("GAMUT_NO_FP16");
    bool fp16 = desc.shader_float16 && !(no_fp16 && *no_fp16 && std::string_view(no_fp16) != "0");
#ifndef SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER
    fp16 = false; // SDL older than 3.4: no way to enable optional Vulkan features
#endif
    bool anisotropy = true;
    SDL_GPUDevice* dev = fp16 ? try_create(true, true) : nullptr;
    if (!dev) {
        fp16 = false;
        dev = try_create(true, false);
    }
    if (!dev) {
        const std::string first = SDL_GetError();
        anisotropy = false;
        dev = try_create(false, false);
        // Last resort: a Windows machine without a Vulkan driver can still run on D3D12, but only
        // when GAMUT_GPU_D3D12_FALLBACK=1. D3D12 has not passed the GPU suite yet (the first
        // WARP runs crashed in the first draw test), so an implicit fallback turned a clean "no GPU
        // device" error into a crash (ADR-0483).
        const char* d3d12_fallback = SDL_getenv("GAMUT_GPU_D3D12_FALLBACK");
        const bool allow_fallback = d3d12_fallback && *d3d12_fallback && std::string_view(d3d12_fallback) != "0";
        if (!dev && !dxil && allow_fallback && driver_name.empty() && !(driver_hint && *driver_hint)) {
            dxil = true;
            anisotropy = true;
            dev = try_create(true, false);
            if (!dev) {
                anisotropy = false;
                dev = try_create(false, false);
            }
            if (dev) GAMUT_LOG_WARN("rhi", "no Vulkan/Metal device ({}); using {}", first, SDL_GetGPUDeviceDriver(dev));
        }
        if (!dev) return make_error(ErrorCode::DeviceError, std::format("no compatible GPU device: {}", first));
        if (!anisotropy) GAMUT_LOG_WARN("rhi", "GPU device created without anisotropic filtering ({})", first);
    }
    if (dxil) formats |= SDL_GPU_SHADERFORMAT_DXIL;

    auto device = std::unique_ptr<Device>(new Device());
    device->device_ = dev;
    device->impl_ = std::make_unique<Impl>();
#if GAMUT_RHI_OPENXR
    if (desc.xr.enable) {
        device->xr_.instance = reinterpret_cast<std::uint64_t>(xr_instance);
        device->xr_.system = static_cast<std::uint64_t>(xr_system);
        device->xr_.get_instance_proc_addr = reinterpret_cast<void*>(SDL_OpenXR_GetXrGetInstanceProcAddr());
        GAMUT_LOG_INFO("rhi", "OpenXR instance created (system {})", device->xr_.system);
    }
#endif
    device->impl_->formats = SDL_GetGPUShaderFormats(dev) & formats;
    const std::string driver = SDL_GetGPUDeviceDriver(dev);
    auto& caps = device->caps_;
    caps.driver_name = driver;
    caps.backend = driver == "vulkan" ? Backend::Vulkan : driver == "metal" ? Backend::Metal : driver == "direct3d12" ? Backend::D3D12 : Backend::Unknown;
    caps.bc_compression = SDL_GPUTextureSupportsFormat(dev, SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM_SRGB, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    caps.astc_compression = SDL_GPUTextureSupportsFormat(dev, SDL_GPU_TEXTUREFORMAT_ASTC_4x4_UNORM_SRGB, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    caps.anisotropy = anisotropy;
    caps.depth_clamp = false; // never requested (see above): pipelines asking for it clip instead
    caps.compute = true; // every SDL_GPU backend has compute and indirect draws
    // The options struct is Vulkan-only: other backends ignore it, so only a Vulkan device that
    // was created with it has the feature. (Metal always has half, but the MSL variant is not
    // verified yet; ADR-0137.)
    caps.shader_float16 = fp16 && caps.backend == Backend::Vulkan;
    caps.max_texture_size = 8192; // SDL_GPU guaranteed minimum on supported devices
    for (std::uint32_t s : {8u, 4u, 2u}) {
        if (SDL_GPUTextureSupportsSampleCount(dev, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, to_sdl_samples(s))) {
            caps.max_msaa = s;
            break;
        }
    }
    const SDL_PropertiesID info = SDL_GetGPUDeviceProperties(dev);
    const char* name = SDL_GetStringProperty(info, SDL_PROP_GPU_DEVICE_NAME_STRING, nullptr);
    const char* drv = SDL_GetStringProperty(info, SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING, nullptr);
    if (name) caps.driver_name = std::format("{} ({}{}{})", driver, name, drv ? ", " : "", drv ? drv : "");
    GAMUT_LOG_INFO("rhi", "GPU device: {} msaa<={} bc={} astc={} fp16={}", caps.driver_name, caps.max_msaa, caps.bc_compression,
                    caps.astc_compression, caps.shader_float16);
    device->impl_->timed_passes = &device->stats_.gpu_timed_passes;
#if GAMUT_SDL_GPU_TIMESTAMPS
    device->impl_->ns_per_tick = SDL_GetGPUTimestampFrequency(dev);
#endif
    if (const char* t = SDL_getenv("GAMUT_GPU_TIMING"); t && *t && std::string_view(t) != "0") {
        if (!device->set_gpu_timing(true)) GAMUT_LOG_WARN("rhi", "GAMUT_GPU_TIMING ignored: this build or device has no GPU timestamps");
    }
    if (const char* fail = desc.env_fault_injection ? SDL_getenv("GAMUT_GPU_FAIL") : nullptr; fail && *fail) {
        // Fault injection for device-loss tests: <commandbuffer|swapchain|submit>[@frames].
        const std::string_view spec(fail);
        const auto at = spec.find('@');
        const std::string_view kind = spec.substr(0, at);
        const GpuFailure k = kind == "commandbuffer" ? GpuFailure::CommandBuffer
                             : kind == "swapchain"   ? GpuFailure::Swapchain
                             : kind == "submit"      ? GpuFailure::Submit
                                                     : GpuFailure::None;
        std::uint64_t after = 0;
        if (at != std::string_view::npos) after = std::strtoull(std::string(spec.substr(at + 1)).c_str(), nullptr, 10);
        if (k == GpuFailure::None) GAMUT_LOG_WARN("rhi", "GAMUT_GPU_FAIL='{}' ignored (commandbuffer|swapchain|submit[@frames])", spec);
        else GAMUT_LOG_WARN("rhi", "fault injection: {} fails from frame {}", to_string(k), after);
        device->inject_failure(k, after);
    }
    return device;
}

Device::~Device() {
    if (impl_ && impl_->gl) {
        impl_->gl.reset();
        return;
    }
    if (!device_) return;
    auto* dev = static_cast<SDL_GPUDevice*>(device_);
    finish_pipeline_builds(); // parked results are slot-map pipelines, released below
    SDL_WaitForGPUIdle(dev);
    impl_->release_in_flight(dev);
    impl_->release_timing_blocks(dev);
    for (auto& e : impl_->pipelines.entries)
        if (e.alive) SDL_ReleaseGPUGraphicsPipeline(dev, e.value.pipe);
    for (auto& e : impl_->compute_pipelines.entries)
        if (e.alive) SDL_ReleaseGPUComputePipeline(dev, e.value);
    for (auto& e : impl_->shaders.entries)
        if (e.alive) SDL_ReleaseGPUShader(dev, e.value);
    for (auto& e : impl_->samplers.entries)
        if (e.alive) SDL_ReleaseGPUSampler(dev, e.value);
    for (auto& e : impl_->buffers.entries)
        if (e.alive) SDL_ReleaseGPUBuffer(dev, e.value.buf);
    for (auto& e : impl_->textures.entries)
        if (e.alive && !e.value.external) SDL_ReleaseGPUTexture(dev, e.value.tex);
    if (impl_->upload) SDL_ReleaseGPUTransferBuffer(dev, impl_->upload);
    for (SDL_Window* w : impl_->windows) SDL_ReleaseWindowFromGPUDevice(dev, w);
    for (auto& t : impl_->headless_targets)
        if (t.tex) SDL_ReleaseGPUTexture(dev, t.tex);
    SDL_DestroyGPUDevice(dev);
#if GAMUT_RHI_OPENXR
    // SDL hands the XrInstance it created to the application and does not destroy it with the
    // device (the OpenXR loader allows one instance at a time, so a leaked one blocks the next XR
    // device). Destroyed after the device, whose Vulkan objects the runtime created through it.
    if (xr_.instance && xr_.get_instance_proc_addr) {
        const auto gpa = reinterpret_cast<PFN_xrGetInstanceProcAddr>(xr_.get_instance_proc_addr);
        const auto instance = reinterpret_cast<XrInstance>(xr_.instance);
        PFN_xrDestroyInstance destroy_instance = nullptr;
        if (gpa(instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&destroy_instance)) == XR_SUCCESS && destroy_instance)
            (void)destroy_instance(instance);
        xr_ = {};
    }
#endif
}

Status Device::attach_window(platform::Window& window, PresentMode mode) {
    if (auto* gl = impl_->gl.get()) return gl->attach_window(window, mode);
    auto* dev = static_cast<SDL_GPUDevice*>(device_);
    auto* w = static_cast<SDL_Window*>(window.native());
    if (const char* hv = SDL_getenv("GAMUT_HEADLESS_GPU"); hv && *hv && *hv != '0') {
        if (!impl_->headless) GAMUT_LOG_INFO("rhi", "headless swapchain: rendering without presenting (GAMUT_HEADLESS_GPU)");
        impl_->headless = true;
        for (auto& t : impl_->headless_targets)
            if (t.window == w) return {};
        impl_->headless_targets.push_back({w, nullptr, 0, 0});
        return {};
    }
    if (!SDL_ClaimWindowForGPUDevice(dev, w)) return make_error(ErrorCode::DeviceError, std::format("claim window failed: {}", SDL_GetError()));
    impl_->windows.push_back(w);
    SDL_GPUPresentMode pm = SDL_GPU_PRESENTMODE_VSYNC;
    if (mode == PresentMode::Immediate && SDL_WindowSupportsGPUPresentMode(dev, w, SDL_GPU_PRESENTMODE_IMMEDIATE)) pm = SDL_GPU_PRESENTMODE_IMMEDIATE;
    if (mode == PresentMode::Mailbox && SDL_WindowSupportsGPUPresentMode(dev, w, SDL_GPU_PRESENTMODE_MAILBOX)) pm = SDL_GPU_PRESENTMODE_MAILBOX;
    SDL_SetGPUSwapchainParameters(dev, w, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, pm);
    return {};
}

void Device::detach_window(platform::Window& window) {
    if (auto* gl = impl_->gl.get()) return gl->detach_window(window);
    auto* w = static_cast<SDL_Window*>(window.native());
    for (auto ht = impl_->headless_targets.begin(); ht != impl_->headless_targets.end(); ++ht) {
        if (ht->window != w) continue;
        SDL_WaitForGPUIdle(static_cast<SDL_GPUDevice*>(device_));
        if (ht->tex) SDL_ReleaseGPUTexture(static_cast<SDL_GPUDevice*>(device_), ht->tex);
        impl_->headless_targets.erase(ht);
        return;
    }
    auto it = std::find(impl_->windows.begin(), impl_->windows.end(), w);
    if (it == impl_->windows.end()) return;
    SDL_WaitForGPUIdle(static_cast<SDL_GPUDevice*>(device_));
    SDL_ReleaseWindowFromGPUDevice(static_cast<SDL_GPUDevice*>(device_), w);
    impl_->windows.erase(it);
}

Format Device::swapchain_format(platform::Window& window) const {
    if (impl_->gl) return Format::RGBA8_UNORM;
    for (auto& t : impl_->headless_targets)
        if (t.window == window.native()) return Format::RGBA8_UNORM;
    return from_sdl(SDL_GetGPUSwapchainTextureFormat(static_cast<SDL_GPUDevice*>(device_), static_cast<SDL_Window*>(window.native())));
}

bool Device::supports_format(Format format, std::uint32_t usage) const {
    if (auto* gl = impl_->gl.get()) return gl->supports_format(format, usage);
    return SDL_GPUTextureSupportsFormat(static_cast<SDL_GPUDevice*>(device_), to_sdl(format), SDL_GPU_TEXTURETYPE_2D, to_sdl_usage(usage));
}

bool Device::supports_samples(Format format, std::uint32_t samples) const {
    if (samples <= 1) return true;
    if (samples > caps_.max_msaa) return false;
    if (auto* gl = impl_->gl.get()) return gl->supports_format(format, rhi::is_depth(format) ? TextureUsageDepthTarget : TextureUsageColorTarget);
    return SDL_GPUTextureSupportsSampleCount(static_cast<SDL_GPUDevice*>(device_), to_sdl(format), to_sdl_samples(samples));
}

Result<TextureHandle> Device::create_texture(const TextureDesc& desc) {
    if (auto* gl = impl_->gl.get()) return gl->create_texture(desc);
    if (desc.width == 0 || desc.height == 0) return make_error(ErrorCode::InvalidArgument, "texture dimensions must be non-zero");
    SDL_GPUTextureCreateInfo ci{};
    ci.type = desc.type == TextureType::Cube ? SDL_GPU_TEXTURETYPE_CUBE
              : desc.type == TextureType::Tex2DArray ? SDL_GPU_TEXTURETYPE_2D_ARRAY
              : desc.type == TextureType::Tex3D ? SDL_GPU_TEXTURETYPE_3D
                                                : SDL_GPU_TEXTURETYPE_2D;
    ci.format = to_sdl(desc.format);
    ci.usage = to_sdl_usage(desc.usage);
    ci.width = desc.width;
    ci.height = desc.height;
    ci.layer_count_or_depth = desc.type == TextureType::Cube ? 6 : desc.depth_or_layers;
    ci.num_levels = std::max(1u, desc.mip_levels);
    ci.sample_count = to_sdl_samples(desc.sample_count);
    if (ci.format == SDL_GPU_TEXTUREFORMAT_INVALID) return make_error(ErrorCode::Unsupported, "unsupported texture format");
    SDL_GPUTexture* t = SDL_CreateGPUTexture(static_cast<SDL_GPUDevice*>(device_), &ci);
    if (!t) return make_error(ErrorCode::DeviceError, std::format("create texture '{}' failed: {}", desc.name, SDL_GetError()));
    if (!desc.name.empty()) SDL_SetGPUTextureName(static_cast<SDL_GPUDevice*>(device_), t, desc.name.c_str());
    TextureEntry e{t, desc, false, texture_bytes(desc)};
    stats_.texture_bytes += e.bytes;
    auto h = impl_->textures.insert<TextureHandle>(std::move(e));
    stats_.live_textures = impl_->textures.live;
    return h;
}

TextureHandle Device::wrap_transient_texture(void* native, std::uint32_t w, std::uint32_t h, Format f) {
    if (impl_->gl) return {}; // GLES has no external textures
    TextureDesc d;
    d.name = "swapchain";
    d.width = w;
    d.height = h;
    d.format = f;
    d.usage = TextureUsageColorTarget;
    auto handle = impl_->textures.insert<TextureHandle>(TextureEntry{static_cast<SDL_GPUTexture*>(native), d, true, 0});
    impl_->transient.push_back(handle);
    return handle;
}

bool Device::xr_supported() noexcept { return GAMUT_RHI_OPENXR != 0; }

#if GAMUT_RHI_OPENXR
namespace {
// XR handles are pointers on 64-bit targets and integers on 32-bit ones (XR_DEFINE_HANDLE).
template <class Handle> Handle xr_handle(std::uint64_t v) noexcept {
    if constexpr (std::is_pointer_v<Handle>) return reinterpret_cast<Handle>(static_cast<std::uintptr_t>(v));
    else return static_cast<Handle>(v);
}
template <class Handle> std::uint64_t xr_value(Handle h) noexcept {
    if constexpr (std::is_pointer_v<Handle>) return reinterpret_cast<std::uintptr_t>(h);
    else return static_cast<std::uint64_t>(h);
}
} // namespace
#endif

Result<std::uint64_t> Device::create_xr_session(const void* create_info) {
#if GAMUT_RHI_OPENXR
    if (!xr_.valid()) return make_error(ErrorCode::InvalidArgument, "device was not created with DeviceDesc::xr.enable");
    XrSession session = XR_NULL_HANDLE;
    const XrResult r = SDL_CreateGPUXRSession(static_cast<SDL_GPUDevice*>(device_), static_cast<const XrSessionCreateInfo*>(create_info), &session);
    if (r != XR_SUCCESS) return make_error(ErrorCode::DeviceError, std::format("xrCreateSession failed ({}): {}", static_cast<int>(r), SDL_GetError()));
    return xr_value(session);
#else
    (void)create_info;
    return make_error(ErrorCode::Unsupported, "OpenXR needs SDL 3.6: configure with -DGAMUT_SDL_PREVIEW=ON");
#endif
}

std::vector<Format> Device::xr_swapchain_formats(std::uint64_t session) {
    std::vector<Format> out;
#if GAMUT_RHI_OPENXR
    if (!xr_.valid()) return out;
    int count = 0;
    SDL_GPUTextureFormat* formats = SDL_GetGPUXRSwapchainFormats(static_cast<SDL_GPUDevice*>(device_), xr_handle<XrSession>(session), &count);
    for (int i = 0; formats && i < count; ++i)
        if (const Format f = from_sdl(formats[i]); f != Format::Invalid) out.push_back(f);
    SDL_free(formats);
#else
    (void)session;
#endif
    return out;
}

Result<XrSwapchainImages> Device::create_xr_swapchain(std::uint64_t session, const void* create_info, Format format) {
#if GAMUT_RHI_OPENXR
    if (!xr_.valid()) return make_error(ErrorCode::InvalidArgument, "device was not created with DeviceDesc::xr.enable");
    const auto* ci = static_cast<const XrSwapchainCreateInfo*>(create_info);
    XrSwapchain swapchain = XR_NULL_HANDLE;
    SDL_GPUTexture** textures = nullptr;
    auto* dev = static_cast<SDL_GPUDevice*>(device_);
    const XrResult r = SDL_CreateGPUXRSwapchain(dev, xr_handle<XrSession>(session), ci, to_sdl(format), &swapchain, &textures);
    if (r != XR_SUCCESS) return make_error(ErrorCode::DeviceError, std::format("xrCreateSwapchain failed ({}): {}", static_cast<int>(r), SDL_GetError()));
    // SDL sizes the image array by xrEnumerateSwapchainImages; ask the runtime for that count.
    auto gpa = reinterpret_cast<PFN_xrGetInstanceProcAddr>(xr_.get_instance_proc_addr);
    PFN_xrEnumerateSwapchainImages enumerate = nullptr;
    std::uint32_t count = 0;
    if (gpa(xr_handle<XrInstance>(xr_.instance), "xrEnumerateSwapchainImages", reinterpret_cast<PFN_xrVoidFunction*>(&enumerate)) != XR_SUCCESS ||
        !enumerate || enumerate(swapchain, 0, &count, nullptr) != XR_SUCCESS) {
        SDL_DestroyGPUXRSwapchain(dev, swapchain, textures);
        return make_error(ErrorCode::DeviceError, "xrEnumerateSwapchainImages failed");
    }
    XrSwapchainImages out;
    out.swapchain = xr_value(swapchain);
    out.format = format;
    out.width = ci->width;
    out.height = ci->height;
    out.native = textures;
    TextureDesc d;
    d.name = "xr swapchain";
    d.width = ci->width;
    d.height = ci->height;
    d.format = format;
    d.usage = TextureUsageColorTarget;
    for (std::uint32_t i = 0; i < count; ++i)
        out.images.push_back(impl_->textures.insert<TextureHandle>(TextureEntry{textures[i], d, true, 0}));
    return out;
#else
    (void)session;
    (void)create_info;
    (void)format;
    return make_error(ErrorCode::Unsupported, "OpenXR needs SDL 3.6: configure with -DGAMUT_SDL_PREVIEW=ON");
#endif
}

void Device::destroy_xr_swapchain(XrSwapchainImages& swapchain) {
#if GAMUT_RHI_OPENXR
    if (swapchain.swapchain == 0) return;
    auto* dev = static_cast<SDL_GPUDevice*>(device_);
    SDL_WaitForGPUIdle(dev);
    for (auto h : swapchain.images) destroy(h); // external entries: only the slot is freed
    SDL_DestroyGPUXRSwapchain(dev, xr_handle<XrSwapchain>(swapchain.swapchain), static_cast<SDL_GPUTexture**>(swapchain.native));
#endif
    swapchain = {};
}

const TextureDesc* Device::describe(TextureHandle h) const {
    if (auto* gl = impl_->gl.get()) return gl->describe(h);
    auto* e = impl_->textures.get(h);
    return e ? &e->desc : nullptr;
}

Result<BufferHandle> Device::create_buffer(const BufferDesc& desc) {
    if (auto* gl = impl_->gl.get()) return gl->create_buffer(desc);
    if (desc.size == 0) return make_error(ErrorCode::InvalidArgument, "buffer size must be non-zero");
    SDL_GPUBufferCreateInfo ci{};
    if (desc.usage & BufferUsageVertex) ci.usage |= SDL_GPU_BUFFERUSAGE_VERTEX;
    if (desc.usage & BufferUsageIndex) ci.usage |= SDL_GPU_BUFFERUSAGE_INDEX;
    if (desc.usage & BufferUsageIndirect) ci.usage |= SDL_GPU_BUFFERUSAGE_INDIRECT;
    if (desc.usage & BufferUsageStorageRead) ci.usage |= SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
    if (desc.usage & BufferUsageStorageWrite) ci.usage |= SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
    if (desc.usage & BufferUsageComputeRead) ci.usage |= SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ;
    ci.size = desc.size;
    SDL_GPUBuffer* b = SDL_CreateGPUBuffer(static_cast<SDL_GPUDevice*>(device_), &ci);
    if (!b) return make_error(ErrorCode::DeviceError, std::format("create buffer '{}' failed: {}", desc.name, SDL_GetError()));
    if (!desc.name.empty()) SDL_SetGPUBufferName(static_cast<SDL_GPUDevice*>(device_), b, desc.name.c_str());
    stats_.buffer_bytes += desc.size;
    auto h = impl_->buffers.insert<BufferHandle>(BufferEntry{b, desc.size});
    stats_.live_buffers = impl_->buffers.live;
    return h;
}

Result<SamplerHandle> Device::create_sampler(const SamplerDesc& desc) {
    if (auto* gl = impl_->gl.get()) return gl->create_sampler(desc);
    SDL_GPUSamplerCreateInfo ci{};
    ci.min_filter = desc.min_filter == Filter::Linear ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    ci.mag_filter = desc.mag_filter == Filter::Linear ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    ci.mipmap_mode = desc.mip_filter == Filter::Linear ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    ci.address_mode_u = to_sdl(desc.address_u);
    ci.address_mode_v = to_sdl(desc.address_v);
    ci.address_mode_w = to_sdl(desc.address_w);
    ci.max_lod = 1000.0f;
    if (desc.max_anisotropy > 1.0f) {
        ci.enable_anisotropy = true;
        ci.max_anisotropy = desc.max_anisotropy;
    }
    if (desc.compare) {
        ci.enable_compare = true;
        ci.compare_op = to_sdl(desc.compare_op);
    }
    SDL_GPUSampler* s = SDL_CreateGPUSampler(static_cast<SDL_GPUDevice*>(device_), &ci);
    if (!s) return make_error(ErrorCode::DeviceError, std::format("create sampler failed: {}", SDL_GetError()));
    auto h = impl_->samplers.insert<SamplerHandle>(s);
    stats_.live_samplers = impl_->samplers.live;
    return h;
}

Result<ShaderHandle> Device::create_shader(const ShaderDesc& desc) {
    if (auto* gl = impl_->gl.get()) return gl->create_shader(desc);
    SDL_GPUShaderCreateInfo ci{};
    ci.stage = desc.stage == ShaderStage::Vertex ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT;
    ci.num_samplers = desc.samplers;
    ci.num_storage_textures = desc.storage_textures;
    ci.num_storage_buffers = desc.storage_buffers;
    ci.num_uniform_buffers = desc.uniform_buffers;
    std::string entry = desc.entry;
    if ((impl_->formats & SDL_GPU_SHADERFORMAT_SPIRV) && !desc.spirv.empty()) {
        ci.format = SDL_GPU_SHADERFORMAT_SPIRV;
        ci.code = desc.spirv.data();
        ci.code_size = desc.spirv.size();
    } else if ((impl_->formats & SDL_GPU_SHADERFORMAT_MSL) && !desc.msl.empty()) {
        ci.format = SDL_GPU_SHADERFORMAT_MSL;
        ci.code = reinterpret_cast<const Uint8*>(desc.msl.data());
        ci.code_size = desc.msl.size();
        if (entry == "main") entry = "main0"; // SPIRV-Cross renames main for MSL
    } else if ((impl_->formats & SDL_GPU_SHADERFORMAT_DXIL) && !desc.dxil.empty()) {
        ci.format = SDL_GPU_SHADERFORMAT_DXIL; // SPIRV-Cross keeps "main" for HLSL
        ci.code = desc.dxil.data();
        ci.code_size = desc.dxil.size();
    } else {
        return make_error(ErrorCode::Unsupported, std::format("shader '{}' has no bytecode for backend {}", desc.name, caps_.driver_name));
    }
    ci.entrypoint = entry.c_str();
    SDL_GPUShader* s = SDL_CreateGPUShader(static_cast<SDL_GPUDevice*>(device_), &ci);
    if (!s) return make_error(ErrorCode::DeviceError, std::format("create shader '{}' failed: {}", desc.name, SDL_GetError()));
    auto h = impl_->shaders.insert<ShaderHandle>(s);
    stats_.live_shaders = impl_->shaders.live;
    return h;
}

namespace {
// Everything SDL_CreateGPUGraphicsPipeline reads, owned, so a worker thread can build from it while
// the caller's PipelineDesc goes away (ADR-1653).
struct PipelineRecipe {
    std::vector<SDL_GPUVertexBufferDescription> vbs;
    std::vector<SDL_GPUVertexAttribute> attrs;
    std::vector<SDL_GPUColorTargetDescription> colors;
    SDL_GPUGraphicsPipelineCreateInfo ci{};
    SDL_GPUGraphicsPipeline* build(SDL_GPUDevice* dev) {
        ci.vertex_input_state.vertex_buffer_descriptions = vbs.data();
        ci.vertex_input_state.num_vertex_buffers = static_cast<Uint32>(vbs.size());
        ci.vertex_input_state.vertex_attributes = attrs.data();
        ci.vertex_input_state.num_vertex_attributes = static_cast<Uint32>(attrs.size());
        ci.target_info.color_target_descriptions = colors.data();
        ci.target_info.num_color_targets = static_cast<Uint32>(colors.size());
        return SDL_CreateGPUGraphicsPipeline(dev, &ci);
    }
};
} // namespace

static Result<PipelineRecipe> pipeline_recipe(SlotMap<SDL_GPUShader*>& shaders, const PipelineDesc& desc, bool depth_clamp_cap) {
    SDL_GPUShader** vs = shaders.get(desc.vertex);
    SDL_GPUShader** fs = shaders.get(desc.fragment);
    if (!vs || !fs) return make_error(ErrorCode::InvalidArgument, std::format("pipeline '{}' references invalid shaders", desc.name));
    PipelineRecipe r;
    for (const auto& vb : desc.vertex_buffers)
        r.vbs.push_back({vb.slot, vb.stride, vb.per_instance ? SDL_GPU_VERTEXINPUTRATE_INSTANCE : SDL_GPU_VERTEXINPUTRATE_VERTEX, 0});
    for (const auto& a : desc.attributes) r.attrs.push_back({a.location, a.buffer_slot, to_sdl(a.format), a.offset});
    for (const auto& c : desc.color_targets) r.colors.push_back({to_sdl(c.format), to_sdl(c.blend)});
    SDL_GPUGraphicsPipelineCreateInfo& ci = r.ci;
    ci.vertex_shader = *vs;
    ci.fragment_shader = *fs;
    switch (desc.primitive) {
    case Primitive::TriangleList: ci.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST; break;
    case Primitive::TriangleStrip: ci.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP; break;
    case Primitive::LineList: ci.primitive_type = SDL_GPU_PRIMITIVETYPE_LINELIST; break;
    case Primitive::LineStrip: ci.primitive_type = SDL_GPU_PRIMITIVETYPE_LINESTRIP; break;
    case Primitive::PointList: ci.primitive_type = SDL_GPU_PRIMITIVETYPE_POINTLIST; break;
    }
    ci.rasterizer_state.fill_mode = desc.wireframe ? SDL_GPU_FILLMODE_LINE : SDL_GPU_FILLMODE_FILL;
    ci.rasterizer_state.cull_mode = desc.cull == CullMode::None ? SDL_GPU_CULLMODE_NONE : desc.cull == CullMode::Front ? SDL_GPU_CULLMODE_FRONT : SDL_GPU_CULLMODE_BACK;
    ci.rasterizer_state.front_face = desc.front_face == FrontFace::CounterClockwise ? SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE : SDL_GPU_FRONTFACE_CLOCKWISE;
    if (desc.depth_bias_constant != 0.0f || desc.depth_bias_slope != 0.0f) {
        ci.rasterizer_state.enable_depth_bias = true;
        ci.rasterizer_state.depth_bias_constant_factor = desc.depth_bias_constant;
        ci.rasterizer_state.depth_bias_slope_factor = desc.depth_bias_slope;
    }
    ci.rasterizer_state.enable_depth_clip = !(desc.depth_clamp && depth_clamp_cap);
    ci.multisample_state.sample_count = to_sdl_samples(desc.sample_count);
    ci.multisample_state.enable_alpha_to_coverage = desc.alpha_to_coverage && desc.sample_count > 1;
    ci.depth_stencil_state.enable_depth_test = desc.depth_test;
    ci.depth_stencil_state.enable_depth_write = desc.depth_write;
    ci.depth_stencil_state.compare_op = to_sdl(desc.depth_compare);
    if (desc.depth_format != Format::Invalid) {
        ci.target_info.has_depth_stencil_target = true;
        ci.target_info.depth_stencil_format = to_sdl(desc.depth_format);
    }
    return r;
}

Result<PipelineHandle> Device::create_pipeline(const PipelineDesc& desc) {
    if (auto* gl = impl_->gl.get()) {
        auto r = gl->create_pipeline(desc);
        if (r) impl_->pipeline_names[Impl::key(*r)] = desc.name;
        return r;
    }
    auto recipe = pipeline_recipe(impl_->shaders, desc, caps_.depth_clamp);
    if (!recipe) return std::move(recipe).error();
    SDL_GPUGraphicsPipeline* p = recipe->build(static_cast<SDL_GPUDevice*>(device_));
    if (!p) return make_error(ErrorCode::DeviceError, std::format("create pipeline '{}' failed: {}", desc.name, SDL_GetError()));
    auto h = impl_->pipelines.insert<PipelineHandle>(PipelineEntry{p});
    stats_.live_pipelines = impl_->pipelines.live;
    impl_->pipeline_names[Impl::key(h)] = desc.name;
    return h;
}

bool Device::async_pipelines() const noexcept { return device_ && impl_ && !impl_->gl; }

std::uint64_t Device::begin_pipeline(const PipelineDesc& desc) {
    const std::uint64_t id = impl_->next_build++;
    if (!async_pipelines()) {
        impl_->ready.emplace(id, create_pipeline(desc));
        return id;
    }
    auto recipe = pipeline_recipe(impl_->shaders, desc, caps_.depth_clamp);
    if (!recipe) {
        impl_->ready.emplace(id, std::move(recipe).error());
        return id;
    }
    auto* dev = static_cast<SDL_GPUDevice*>(device_);
    // SDL_GPU's Vulkan, D3D12 and Metal backends lock their shared layout and render-pass caches
    // while creating a pipeline; the driver compile itself is thread-safe in all three APIs.
    Impl::PipelineBuild b;
    b.name = desc.name;
    b.job = std::async(std::launch::async, [dev, r = std::move(recipe).value()]() mutable {
        SDL_GPUGraphicsPipeline* p = r.build(dev);
        return std::pair<SDL_GPUGraphicsPipeline*, std::string>{p, p ? std::string{} : std::string(SDL_GetError())};
    });
    impl_->builds.emplace(id, std::move(b));
    return id;
}

std::optional<Result<PipelineHandle>> Device::poll_pipeline(std::uint64_t build) {
    if (auto it = impl_->ready.find(build); it != impl_->ready.end()) {
        Result<PipelineHandle> r = std::move(it->second);
        impl_->ready.erase(it);
        return r;
    }
    auto it = impl_->builds.find(build);
    if (it == impl_->builds.end()) return Result<PipelineHandle>(make_error(ErrorCode::InvalidArgument, "unknown pipeline build"));
    if (it->second.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return std::nullopt;
    auto [p, error] = it->second.job.get();
    const std::string name = std::move(it->second.name);
    impl_->builds.erase(it);
    if (!p) return Result<PipelineHandle>(make_error(ErrorCode::DeviceError, std::format("create pipeline '{}' failed: {}", name, error)));
    auto h = impl_->pipelines.insert<PipelineHandle>(PipelineEntry{p});
    stats_.live_pipelines = impl_->pipelines.live;
    impl_->pipeline_names[Impl::key(h)] = name;
    return Result<PipelineHandle>(h);
}

std::uint32_t Device::pending_pipelines() const noexcept {
    return impl_ ? static_cast<std::uint32_t>(impl_->builds.size() + impl_->ready.size()) : 0u;
}

// Finishes every running build and parks its result for poll_pipeline (before a shader is
// destroyed, and at shutdown).
void Device::finish_pipeline_builds() {
    while (!impl_->builds.empty()) {
        const std::uint64_t id = impl_->builds.begin()->first;
        impl_->builds.begin()->second.job.wait();
        auto r = poll_pipeline(id);
        if (r) impl_->ready.emplace(id, std::move(*r));
    }
}

void Device::destroy(TextureHandle h) {
    if (auto* gl = impl_->gl.get()) return gl->destroy(h);
    TextureEntry e;
    if (!impl_->textures.remove(h, e)) return;
    if (!e.external) SDL_ReleaseGPUTexture(static_cast<SDL_GPUDevice*>(device_), e.tex);
    stats_.texture_bytes -= e.bytes;
    stats_.live_textures = impl_->textures.live;
}
void Device::destroy(BufferHandle h) {
    if (auto* gl = impl_->gl.get()) return gl->destroy(h);
    BufferEntry e;
    if (!impl_->buffers.remove(h, e)) return;
    SDL_ReleaseGPUBuffer(static_cast<SDL_GPUDevice*>(device_), e.buf);
    stats_.buffer_bytes -= e.size;
    stats_.live_buffers = impl_->buffers.live;
}
void Device::destroy(SamplerHandle h) {
    if (auto* gl = impl_->gl.get()) return gl->destroy(h);
    SDL_GPUSampler* s = nullptr;
    if (!impl_->samplers.remove(h, s)) return;
    SDL_ReleaseGPUSampler(static_cast<SDL_GPUDevice*>(device_), s);
    stats_.live_samplers = impl_->samplers.live;
}
void Device::destroy(ShaderHandle h) {
    if (auto* gl = impl_->gl.get()) return gl->destroy(h);
    finish_pipeline_builds(); // a running build may read this shader (ADR-1653)
    SDL_GPUShader* s = nullptr;
    if (!impl_->shaders.remove(h, s)) return;
    SDL_ReleaseGPUShader(static_cast<SDL_GPUDevice*>(device_), s);
    stats_.live_shaders = impl_->shaders.live;
}
Result<ComputePipelineHandle> Device::create_compute_pipeline(const ComputePipelineDesc& desc) {
    if (impl_->gl) return make_error(ErrorCode::Unsupported, std::format("compute pipeline '{}': GLES has no compute", desc.name));
    SDL_GPUComputePipelineCreateInfo ci{};
    std::string entry = desc.entry;
    if ((impl_->formats & SDL_GPU_SHADERFORMAT_SPIRV) && !desc.spirv.empty()) {
        ci.format = SDL_GPU_SHADERFORMAT_SPIRV;
        ci.code = desc.spirv.data();
        ci.code_size = desc.spirv.size();
    } else if ((impl_->formats & SDL_GPU_SHADERFORMAT_MSL) && !desc.msl.empty()) {
        ci.format = SDL_GPU_SHADERFORMAT_MSL;
        ci.code = reinterpret_cast<const Uint8*>(desc.msl.data());
        ci.code_size = desc.msl.size();
        if (entry == "main") entry = "main0";
    } else if ((impl_->formats & SDL_GPU_SHADERFORMAT_DXIL) && !desc.dxil.empty()) {
        ci.format = SDL_GPU_SHADERFORMAT_DXIL;
        ci.code = desc.dxil.data();
        ci.code_size = desc.dxil.size();
    } else {
        return make_error(ErrorCode::Unsupported,
                          std::format("compute shader '{}' has no bytecode for backend {}", desc.name, caps_.driver_name));
    }
    if (desc.threads_x == 0 || desc.threads_y == 0 || desc.threads_z == 0)
        return make_error(ErrorCode::InvalidArgument, std::format("compute shader '{}' has no workgroup size", desc.name));
    ci.entrypoint = entry.c_str();
    ci.num_samplers = desc.samplers;
    ci.num_readonly_storage_textures = desc.readonly_storage_textures;
    ci.num_readonly_storage_buffers = desc.readonly_storage_buffers;
    ci.num_readwrite_storage_textures = desc.readwrite_storage_textures;
    ci.num_readwrite_storage_buffers = desc.readwrite_storage_buffers;
    ci.num_uniform_buffers = desc.uniform_buffers;
    ci.threadcount_x = desc.threads_x;
    ci.threadcount_y = desc.threads_y;
    ci.threadcount_z = desc.threads_z;
    SDL_GPUComputePipeline* p = SDL_CreateGPUComputePipeline(static_cast<SDL_GPUDevice*>(device_), &ci);
    if (!p) return make_error(ErrorCode::DeviceError, std::format("create compute pipeline '{}' failed: {}", desc.name, SDL_GetError()));
    auto h = impl_->compute_pipelines.insert<ComputePipelineHandle>(p);
    stats_.live_compute_pipelines = impl_->compute_pipelines.live;
    return h;
}

void Device::destroy(ComputePipelineHandle h) {
    if (impl_->gl) return;
    SDL_GPUComputePipeline* p = nullptr;
    if (!impl_->compute_pipelines.remove(h, p)) return;
    SDL_ReleaseGPUComputePipeline(static_cast<SDL_GPUDevice*>(device_), p);
    stats_.live_compute_pipelines = impl_->compute_pipelines.live;
}

void Device::destroy(PipelineHandle h) {
    impl_->pipeline_names.erase(Impl::key(h));
    if (auto* gl = impl_->gl.get()) return gl->destroy(h);
    PipelineEntry e;
    if (!impl_->pipelines.remove(h, e)) return;
    SDL_ReleaseGPUGraphicsPipeline(static_cast<SDL_GPUDevice*>(device_), e.pipe);
    stats_.live_pipelines = impl_->pipelines.live;
}

void* Device::native_texture(TextureHandle h) const {
    if (impl_->gl) return nullptr;
    auto* e = impl_->textures.get(h);
    return e ? e->tex : nullptr;
}
void* Device::native_sampler(SamplerHandle h) const {
    if (impl_->gl) return nullptr;
    auto* s = impl_->samplers.get(h);
    return s ? *s : nullptr;
}
void* Device::native_buffer(BufferHandle h) const {
    if (impl_->gl) return nullptr;
    auto* e = impl_->buffers.get(h);
    return e ? e->buf : nullptr;
}
void* Device::native_pipeline(PipelineHandle h) const {
    if (impl_->gl) return nullptr;
    auto* e = impl_->pipelines.get(h);
    return e ? e->pipe : nullptr;
}

const char* to_string(GpuFailure f) noexcept {
    switch (f) {
    case GpuFailure::None: return "none";
    case GpuFailure::CommandBuffer: return "command buffer acquisition";
    case GpuFailure::Swapchain: return "swapchain acquisition";
    case GpuFailure::Submit: return "command submission";
    }
    return "unknown";
}

std::string Device::lost_reason() const {
    if (!health_.lost) return {};
    return std::format("GPU device lost: {} failed {} times in a row ({})", to_string(health_.last_failure),
                       health_.consecutive[static_cast<int>(health_.last_failure)],
                       health_.last_error.empty() ? "no driver message" : health_.last_error);
}

void Device::inject_failure(GpuFailure kind, std::uint64_t after_frames) noexcept {
    inject_kind_ = kind;
    inject_after_ = after_frames;
}

bool Device::injected(GpuFailure kind) const noexcept {
    return inject_kind_ != GpuFailure::None && inject_kind_ == kind && stats_.frames_submitted >= inject_after_;
}

void Device::record_failure(GpuFailure kind, const char* error) {
    auto& n = health_.consecutive[static_cast<int>(kind)];
    ++n;
    ++health_.failures;
    health_.last_failure = kind;
    health_.last_error = error ? error : "";
    // Log the first failure of a run and the moment it becomes a lost device, not every frame.
    if (n == 1) GAMUT_LOG_ERROR("rhi", "{} failed: {}", to_string(kind), health_.last_error);
    if (n >= kDeviceLostAfterFailures && !health_.lost) {
        health_.lost = true;
        GAMUT_LOG_ERROR("rhi", "{}", lost_reason());
    }
}

void Device::record_success(GpuFailure kind) noexcept { health_.consecutive[static_cast<int>(kind)] = 0; }

CommandBuffer Device::begin_commands() {
    if (auto* gl = impl_->gl.get()) {
        if (injected(GpuFailure::CommandBuffer)) {
            record_failure(GpuFailure::CommandBuffer, "injected failure");
            return CommandBuffer(this, nullptr);
        }
        record_success(GpuFailure::CommandBuffer);
        gl->begin_commands();
        return CommandBuffer(this, gl);
    }
    SDL_GPUCommandBuffer* cb = injected(GpuFailure::CommandBuffer)
                                   ? nullptr
                                   : SDL_AcquireGPUCommandBuffer(static_cast<SDL_GPUDevice*>(device_));
    if (!cb) record_failure(GpuFailure::CommandBuffer, injected(GpuFailure::CommandBuffer) ? "injected failure" : SDL_GetError());
    else record_success(GpuFailure::CommandBuffer);
    CommandBuffer out(this, cb);
    if (cb && impl_->timing) {
        auto* dev = static_cast<SDL_GPUDevice*>(device_);
        impl_->poll_in_flight(dev);
        stats_.submits_in_flight = static_cast<std::uint32_t>(impl_->in_flight.size());
        out.timing_ = impl_->acquire_timing_block(dev);
    }
    return out;
}

bool Device::gpu_timing_supported() const noexcept { return !impl_->gl && impl_->ns_per_tick > 0.0f; }

bool Device::set_gpu_timing(bool enabled) {
    impl_->timing = enabled && gpu_timing_supported();
    return impl_->timing;
}

bool Device::gpu_timing() const noexcept { return impl_->timing; }

std::vector<GpuPassTiming> Device::take_gpu_timings() {
    if (!impl_->gl && device_) {
        impl_->poll_in_flight(static_cast<SDL_GPUDevice*>(device_));
        stats_.submits_in_flight = static_cast<std::uint32_t>(impl_->in_flight.size());
    }
    std::vector<GpuPassTiming> out;
    out.swap(impl_->timing_results);
    return out;
}

void CommandBuffer::set_timing_label(std::string_view label) {
    if (timing_) label_.assign(label);
    if (auto* c = device_->impl_->capture.get()) {
        c->label.assign(label.empty() ? std::string_view("pass") : label);
        c->label_draws = 0;
    }
}

const char* to_string(DrawKind k) noexcept {
    switch (k) {
    case DrawKind::Draw: return "draw";
    case DrawKind::Indexed: return "indexed";
    case DrawKind::Indirect: return "indirect";
    }
    return "draw";
}

void Device::begin_draw_capture(DrawCaptureDesc desc) {
    impl_->capture = std::make_unique<Impl::DrawCaptureState>();
    impl_->capture->desc = std::move(desc);
}

DrawCapture Device::end_draw_capture() {
    if (!impl_->capture) return {};
    DrawCapture out = std::move(impl_->capture->out);
    impl_->capture.reset();
    return out;
}

bool Device::draw_capture_active() const noexcept { return impl_->capture != nullptr; }

bool CommandBuffer::next_timestamp(void* info) {
    auto* b = static_cast<Device::Impl::TimingBlock*>(timing_);
    if (!b) return false;
    if (b->labels.size() >= kMaxTimedPassesPerCommandBuffer) {
        device_->stats_.gpu_untimed_passes++;
        return false;
    }
#if GAMUT_SDL_GPU_TIMESTAMPS
    const auto at = static_cast<Uint32>(b->labels.size() * 16);
    *static_cast<SDL_GPUTimestampInfo*>(info) = {b->query, at, at + 8};
    b->labels.push_back(label_.empty() ? std::string("pass") : label_);
    return true;
#else
    (void)info;
    return false;
#endif
}

void* CommandBuffer::end_timing() {
    auto* timing = static_cast<Device::Impl::TimingBlock*>(timing_);
    timing_ = nullptr;
    label_.clear();
    if (!timing) return nullptr;
    auto& impl = *device_->impl_;
    if (!timing->labels.empty()) {
        // Copy the pass timestamps out after the passes; read back once the fence signals.
        if (SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(static_cast<SDL_GPUCommandBuffer*>(cmd_))) {
            SDL_GPUBufferRegion src{timing->query, 0, static_cast<Uint32>(timing->labels.size() * 16)};
            SDL_GPUTransferBufferLocation dst{timing->download, 0};
            SDL_DownloadFromGPUBuffer(copy, &src, &dst);
            SDL_EndGPUCopyPass(copy);
            timing->frame = device_->stats_.frames_submitted;
        } else {
            timing->labels.clear();
        }
    }
    if (timing->labels.empty()) {
        impl.timing_free.push_back(timing); // nothing timed: no readback needed
        return nullptr;
    }
    return timing;
}

void Device::wait_idle() {
    if (auto* gl = impl_->gl.get()) return gl->wait_idle();
    SDL_WaitForGPUIdle(static_cast<SDL_GPUDevice*>(device_));
    impl_->release_in_flight(static_cast<SDL_GPUDevice*>(device_));
    stats_.submits_in_flight = 0;
}

Result<std::vector<std::uint8_t>> Device::read_texture(TextureHandle h) {
    if (auto* gl = impl_->gl.get()) return gl->read_texture(h);
    auto* e = impl_->textures.get(h);
    if (!e) return make_error(ErrorCode::InvalidArgument, "invalid texture handle");
    const std::uint32_t bpp = bytes_per_pixel(e->desc.format);
    if (bpp == 0) return make_error(ErrorCode::Unsupported, "readback of compressed formats is unsupported");
    auto* dev = static_cast<SDL_GPUDevice*>(device_);
    // 3D textures read back every slice (x fastest, then y, then z); other types read layer 0.
    const std::uint32_t slices = e->desc.type == TextureType::Tex3D ? std::max(1u, e->desc.depth_or_layers) : 1u;
    const std::uint32_t size = e->desc.width * e->desc.height * slices * bpp;
    SDL_GPUTransferBufferCreateInfo ti{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, size, 0};
    SDL_GPUTransferBuffer* tb = SDL_CreateGPUTransferBuffer(dev, &ti);
    if (!tb) return make_error(ErrorCode::DeviceError, SDL_GetError());
    SDL_GPUCommandBuffer* cb = SDL_AcquireGPUCommandBuffer(dev);
    SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cb);
    SDL_GPUTextureRegion region{};
    region.texture = e->tex;
    region.w = e->desc.width;
    region.h = e->desc.height;
    region.d = slices;
    SDL_GPUTextureTransferInfo dst{};
    dst.transfer_buffer = tb;
    SDL_DownloadFromGPUTexture(cp, &region, &dst);
    SDL_EndGPUCopyPass(cp);
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cb);
    SDL_WaitForGPUFences(dev, true, &fence, 1);
    SDL_ReleaseGPUFence(dev, fence);
    std::vector<std::uint8_t> out(size);
    void* mapped = SDL_MapGPUTransferBuffer(dev, tb, false);
    if (mapped) std::memcpy(out.data(), mapped, size);
    SDL_UnmapGPUTransferBuffer(dev, tb);
    SDL_ReleaseGPUTransferBuffer(dev, tb);
    if (!mapped) return make_error(ErrorCode::DeviceError, "map download buffer failed");
    return out;
}

Result<std::vector<std::uint8_t>> Device::read_buffer(BufferHandle h, std::uint32_t offset, std::uint32_t size) {
    if (auto* gl = impl_->gl.get()) return gl->read_buffer(h, offset, size);
    auto* e = impl_->buffers.get(h);
    if (!e) return make_error(ErrorCode::InvalidArgument, "invalid buffer handle");
    if (offset > e->size) return make_error(ErrorCode::InvalidArgument, "read_buffer offset out of range");
    if (size == 0) size = e->size - offset;
    if (size > e->size - offset) return make_error(ErrorCode::InvalidArgument, "read_buffer range out of bounds");
    auto* dev = static_cast<SDL_GPUDevice*>(device_);
    SDL_GPUTransferBufferCreateInfo ti{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, size, 0};
    SDL_GPUTransferBuffer* tb = SDL_CreateGPUTransferBuffer(dev, &ti);
    if (!tb) return make_error(ErrorCode::DeviceError, SDL_GetError());
    SDL_GPUCommandBuffer* cb = SDL_AcquireGPUCommandBuffer(dev);
    SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cb);
    SDL_GPUBufferRegion src{e->buf, offset, size};
    SDL_GPUTransferBufferLocation dst{tb, 0};
    SDL_DownloadFromGPUBuffer(cp, &src, &dst);
    SDL_EndGPUCopyPass(cp);
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cb);
    SDL_WaitForGPUFences(dev, true, &fence, 1);
    SDL_ReleaseGPUFence(dev, fence);
    std::vector<std::uint8_t> out(size);
    void* mapped = SDL_MapGPUTransferBuffer(dev, tb, false);
    if (mapped) std::memcpy(out.data(), mapped, size);
    SDL_UnmapGPUTransferBuffer(dev, tb);
    SDL_ReleaseGPUTransferBuffer(dev, tb);
    if (!mapped) return make_error(ErrorCode::DeviceError, "map download buffer failed");
    return out;
}

// ---- CommandBuffer -------------------------------------------------------------------

CommandBuffer::~CommandBuffer() {
    if (cmd_) {
        GAMUT_LOG_WARN("rhi", "command buffer destroyed without submit; submitting to avoid a leak");
        submit();
    }
}

void CommandBuffer::push_uniforms(ShaderStage stage, std::uint32_t slot, const void* data, std::uint32_t size) {
    if (auto* gl = device_->impl_->gl.get()) return gl->push_uniforms(stage, slot, data, size);
    auto* cb = static_cast<SDL_GPUCommandBuffer*>(cmd_);
    if (stage == ShaderStage::Vertex) SDL_PushGPUVertexUniformData(cb, slot, data, size);
    else if (stage == ShaderStage::Compute) SDL_PushGPUComputeUniformData(cb, slot, data, size);
    else SDL_PushGPUFragmentUniformData(cb, slot, data, size);
}

void CommandBuffer::upload_buffer(BufferHandle buffer, std::uint32_t offset, std::span<const std::uint8_t> data, bool discard) {
    if (data.empty()) return;
    if (auto* gl = device_->impl_->gl.get()) return gl->upload_buffer(buffer, offset, data, discard);
    auto& impl = *device_->impl_;
    auto* entry = impl.buffers.get(buffer);
    if (!entry || offset + data.size() > entry->size) {
        GAMUT_LOG_ERROR("rhi", "upload_buffer out of range or invalid handle");
        return;
    }
    auto* dev = static_cast<SDL_GPUDevice*>(device_->device_);
    const auto size = static_cast<std::uint32_t>(data.size());
    if (impl.upload_size < size) {
        if (impl.upload) SDL_ReleaseGPUTransferBuffer(dev, impl.upload);
        impl.upload_size = std::max<std::uint32_t>(size, std::max<std::uint32_t>(impl.upload_size * 2, 1u << 20));
        SDL_GPUTransferBufferCreateInfo ti{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, impl.upload_size, 0};
        impl.upload = SDL_CreateGPUTransferBuffer(dev, &ti);
    }
    // cycle=true: SDL gives a fresh backing store if the previous one is still in flight.
    void* mapped = SDL_MapGPUTransferBuffer(dev, impl.upload, true);
    std::memcpy(mapped, data.data(), size);
    SDL_UnmapGPUTransferBuffer(dev, impl.upload);
    SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(static_cast<SDL_GPUCommandBuffer*>(cmd_));
    SDL_GPUTransferBufferLocation src{impl.upload, 0};
    SDL_GPUBufferRegion dst{entry->buf, offset, size};
    SDL_UploadToGPUBuffer(cp, &src, &dst, discard);
    SDL_EndGPUCopyPass(cp);
    device_->stats_.uploads++;
    device_->stats_.upload_bytes += size;
}

void CommandBuffer::upload_texture(TextureHandle texture, std::span<const std::uint8_t> pixels, std::uint32_t mip, std::uint32_t layer) {
    if (auto* gl = device_->impl_->gl.get()) return gl->upload_texture(texture, pixels, mip, layer);
    auto& impl = *device_->impl_;
    auto* entry = impl.textures.get(texture);
    if (!entry) {
        GAMUT_LOG_ERROR("rhi", "upload_texture: invalid handle");
        return;
    }
    const TextureDesc& desc = entry->desc;
    if (mip >= std::max(1u, desc.mip_levels)) {
        GAMUT_LOG_ERROR("rhi", "upload_texture '{}': mip {} out of range", desc.name, mip);
        return;
    }
    // 3D textures take the whole volume of the mip (x fastest, then y, then z) and have no layers.
    const bool volume = desc.type == TextureType::Tex3D;
    const std::uint32_t layers = desc.type == TextureType::Cube ? 6u : volume ? 1u : std::max(1u, desc.depth_or_layers);
    if (layer >= layers) {
        GAMUT_LOG_ERROR("rhi", "upload_texture '{}': layer {} out of range", desc.name, layer);
        return;
    }
    const std::uint32_t w = std::max(1u, desc.width >> mip), h = std::max(1u, desc.height >> mip);
    const std::uint32_t d = volume ? std::max(1u, std::max(1u, desc.depth_or_layers) >> mip) : 1u;
    // Too little data would make the GPU read past the staging buffer; compressed formats are
    // checked by their uploaders.
    if (const std::uint32_t bpp = bytes_per_pixel(desc.format);
        bpp > 0 && pixels.size() < static_cast<std::size_t>(w) * h * d * bpp) {
        GAMUT_LOG_ERROR("rhi", "upload_texture '{}': {} bytes for a {}x{}x{} region", desc.name, pixels.size(), w, h, d);
        return;
    }
    auto* dev = static_cast<SDL_GPUDevice*>(device_->device_);
    const auto size = static_cast<std::uint32_t>(pixels.size());
    if (size == 0) return;
    SDL_GPUTransferBufferCreateInfo ti{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size, 0};
    SDL_GPUTransferBuffer* tb = SDL_CreateGPUTransferBuffer(dev, &ti);
    if (!tb) {
        GAMUT_LOG_ERROR("rhi", "upload_texture '{}': {}", desc.name, SDL_GetError());
        return;
    }
    void* mapped = SDL_MapGPUTransferBuffer(dev, tb, false);
    if (!mapped) {
        GAMUT_LOG_ERROR("rhi", "upload_texture '{}': map failed: {}", desc.name, SDL_GetError());
        SDL_ReleaseGPUTransferBuffer(dev, tb);
        return;
    }
    std::memcpy(mapped, pixels.data(), size);
    SDL_UnmapGPUTransferBuffer(dev, tb);
    SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(static_cast<SDL_GPUCommandBuffer*>(cmd_));
    SDL_GPUTextureTransferInfo src{};
    src.transfer_buffer = tb;
    SDL_GPUTextureRegion dst{};
    dst.texture = entry->tex;
    dst.mip_level = mip;
    dst.layer = layer;
    dst.w = w;
    dst.h = h;
    dst.d = d;
    SDL_UploadToGPUTexture(cp, &src, &dst, false);
    SDL_EndGPUCopyPass(cp);
    SDL_ReleaseGPUTransferBuffer(dev, tb); // deferred by SDL until the command buffer completes
    device_->stats_.uploads++;
    device_->stats_.upload_bytes += size;
}

void CommandBuffer::upload_texture_region(TextureHandle texture, std::span<const std::uint8_t> pixels, std::uint32_t x,
                                          std::uint32_t y, std::uint32_t w, std::uint32_t h, std::uint32_t mip, std::uint32_t layer) {
    if (device_->impl_->gl) {
        GAMUT_LOG_ERROR("rhi", "upload_texture_region is not available on OpenGL ES");
        return;
    }
    auto* entry = device_->impl_->textures.get(texture);
    if (!entry) {
        GAMUT_LOG_ERROR("rhi", "upload_texture_region: invalid handle");
        return;
    }
    const TextureDesc& desc = entry->desc;
    const std::uint32_t bpp = bytes_per_pixel(desc.format);
    const bool flat = desc.type == TextureType::Tex2D || desc.type == TextureType::Tex2DArray;
    const std::uint32_t mw = std::max(1u, desc.width >> mip), mh = std::max(1u, desc.height >> mip);
    if (!flat || bpp == 0 || mip >= std::max(1u, desc.mip_levels) || layer >= std::max(1u, desc.depth_or_layers) || w == 0 || h == 0 ||
        x >= mw || y >= mh || w > mw - x || h > mh - y || pixels.size() < static_cast<std::size_t>(w) * h * bpp) {
        GAMUT_LOG_ERROR("rhi", "upload_texture_region '{}': invalid region {}x{} at {},{} (mip {}, layer {})", desc.name, w, h, x, y, mip,
                        layer);
        return;
    }
    auto* dev = static_cast<SDL_GPUDevice*>(device_->device_);
    const auto size = static_cast<std::uint32_t>(static_cast<std::size_t>(w) * h * bpp);
    SDL_GPUTransferBufferCreateInfo ti{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size, 0};
    SDL_GPUTransferBuffer* tb = SDL_CreateGPUTransferBuffer(dev, &ti);
    if (!tb) {
        GAMUT_LOG_ERROR("rhi", "upload_texture_region '{}': {}", desc.name, SDL_GetError());
        return;
    }
    void* mapped = SDL_MapGPUTransferBuffer(dev, tb, false);
    if (!mapped) {
        GAMUT_LOG_ERROR("rhi", "upload_texture_region '{}': map failed: {}", desc.name, SDL_GetError());
        SDL_ReleaseGPUTransferBuffer(dev, tb);
        return;
    }
    std::memcpy(mapped, pixels.data(), size);
    SDL_UnmapGPUTransferBuffer(dev, tb);
    SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(static_cast<SDL_GPUCommandBuffer*>(cmd_));
    SDL_GPUTextureTransferInfo src{};
    src.transfer_buffer = tb;
    SDL_GPUTextureRegion dst{};
    dst.texture = entry->tex;
    dst.mip_level = mip;
    dst.layer = layer;
    dst.x = x;
    dst.y = y;
    dst.w = w;
    dst.h = h;
    dst.d = 1;
    SDL_UploadToGPUTexture(cp, &src, &dst, false);
    SDL_EndGPUCopyPass(cp);
    SDL_ReleaseGPUTransferBuffer(dev, tb);
    device_->stats_.uploads++;
    device_->stats_.upload_bytes += size;
}

void CommandBuffer::generate_mipmaps(TextureHandle texture) {
    if (auto* gl = device_->impl_->gl.get()) return gl->generate_mipmaps(texture);
    if (auto* e = device_->impl_->textures.get(texture); e && e->desc.mip_levels > 1)
        SDL_GenerateMipmapsForGPUTexture(static_cast<SDL_GPUCommandBuffer*>(cmd_), e->tex);
}

TextureHandle CommandBuffer::acquire_swapchain(platform::Window& window, std::uint32_t& width, std::uint32_t& height) {
    SDL_GPUTexture* tex = nullptr;
    width = height = 0;
    GAMUT_PROFILE_SCOPE("gpu.acquire_swapchain"); // waits while the GPU is behind (GPU-bound frames)
    if (!cmd_) return {}; // command buffer acquisition already failed (and was recorded)
    if (device_->injected(GpuFailure::Swapchain)) {
        device_->record_failure(GpuFailure::Swapchain, "injected failure");
        return {};
    }
    if (auto* gl = device_->impl_->gl.get()) {
        device_->record_success(GpuFailure::Swapchain);
        return gl->acquire_swapchain(window, width, height);
    }
    for (auto& t : device_->impl_->headless_targets) {
        if (t.window != window.native()) continue;
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(t.window, &pw, &ph);
        if (pw <= 0 || ph <= 0) return {};
        auto* dev = static_cast<SDL_GPUDevice*>(device_->device_);
        if (!t.tex || t.w != static_cast<std::uint32_t>(pw) || t.h != static_cast<std::uint32_t>(ph)) {
            if (t.tex) {
                SDL_WaitForGPUIdle(dev);
                SDL_ReleaseGPUTexture(dev, t.tex);
            }
            SDL_GPUTextureCreateInfo ci{};
            ci.type = SDL_GPU_TEXTURETYPE_2D;
            ci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
            ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
            ci.width = static_cast<Uint32>(pw);
            ci.height = static_cast<Uint32>(ph);
            ci.layer_count_or_depth = 1;
            ci.num_levels = 1;
            t.tex = SDL_CreateGPUTexture(dev, &ci);
            t.w = static_cast<std::uint32_t>(pw);
            t.h = static_cast<std::uint32_t>(ph);
            if (!t.tex) {
                device_->record_failure(GpuFailure::Swapchain, SDL_GetError());
                return {};
            }
        }
        width = t.w;
        height = t.h;
        device_->record_success(GpuFailure::Swapchain);
        return device_->wrap_transient_texture(t.tex, width, height, Format::RGBA8_UNORM);
    }
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(static_cast<SDL_GPUCommandBuffer*>(cmd_), static_cast<SDL_Window*>(window.native()), &tex, &width, &height)) {
        device_->record_failure(GpuFailure::Swapchain, SDL_GetError());
        return {};
    }
    if (!tex) return {}; // minimized or occluded: not a failure
    device_->record_success(GpuFailure::Swapchain);
    return device_->wrap_transient_texture(tex, width, height, device_->swapchain_format(window));
}

RenderPass CommandBuffer::begin_render_pass(const RenderPassDesc& desc) {
    if (auto* c = device_->impl_->capture.get()) {
        ++c->render_passes;
        c->begin_pass();
    }
    if (auto* gl = device_->impl_->gl.get()) return RenderPass(device_, gl->begin_render_pass(desc) ? gl : nullptr);
    auto& impl = *device_->impl_;
    SDL_GPUColorTargetInfo colors[4]{};
    const auto count = static_cast<Uint32>(std::min<std::size_t>(desc.colors.size(), 4));
    for (Uint32 i = 0; i < count; ++i) {
        const auto& c = desc.colors[i];
        auto* e = impl.textures.get(c.texture);
        if (!e) {
            GAMUT_LOG_ERROR("rhi", "render pass color attachment {} invalid", i);
            return RenderPass(device_, nullptr);
        }
        colors[i].texture = e->tex;
        colors[i].mip_level = c.mip;
        colors[i].layer_or_depth_plane = c.layer;
        colors[i].clear_color = {c.clear.r, c.clear.g, c.clear.b, c.clear.a};
        colors[i].load_op = c.load == LoadOp::Clear ? SDL_GPU_LOADOP_CLEAR : c.load == LoadOp::Load ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_DONT_CARE;
        colors[i].store_op = c.store == StoreOp::Store ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE;
        if (auto* r = impl.textures.get(c.resolve)) {
            colors[i].resolve_texture = r->tex;
            colors[i].store_op = c.store == StoreOp::Store ? SDL_GPU_STOREOP_RESOLVE_AND_STORE : SDL_GPU_STOREOP_RESOLVE;
        }
    }
#if GAMUT_SDL_GPU_TIMESTAMPS
    SDL_GPUDepthStencilTargetInfo2 depth{};
    SDL_GPUDepthStencilTargetInfo2* depth_ptr = nullptr;
#else
    SDL_GPUDepthStencilTargetInfo depth{};
    SDL_GPUDepthStencilTargetInfo* depth_ptr = nullptr;
#endif
    if (auto* d = impl.textures.get(desc.depth.texture)) {
        depth.texture = d->tex;
        depth.clear_depth = desc.depth.clear_depth;
        depth.load_op = desc.depth.load == LoadOp::Clear ? SDL_GPU_LOADOP_CLEAR : desc.depth.load == LoadOp::Load ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_DONT_CARE;
        depth.store_op = desc.depth.store == StoreOp::Store ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE;
        depth.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
        depth.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
        depth_ptr = &depth;
    }
#if GAMUT_SDL_GPU_TIMESTAMPS
    SDL_GPUTimestampInfo ts{};
    SDL_GPURenderPassInfo info{};
    info.color_target_infos = colors;
    info.num_color_targets = count;
    info.depth_stencil_target_info = depth_ptr;
    info.timestamp_info = next_timestamp(&ts) ? &ts : nullptr;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass2(static_cast<SDL_GPUCommandBuffer*>(cmd_), &info);
#else
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(static_cast<SDL_GPUCommandBuffer*>(cmd_), colors, count, depth_ptr);
#endif
    if (!pass) GAMUT_LOG_ERROR("rhi", "begin render pass failed: {}", SDL_GetError());
    return RenderPass(device_, pass);
}

ComputePass CommandBuffer::begin_compute_pass(std::span<const BufferHandle> readwrite_buffers) {
    if (device_->impl_->gl) {
        GAMUT_LOG_ERROR("rhi", "begin compute pass: GLES has no compute");
        return ComputePass(device_, nullptr);
    }
    auto& impl = *device_->impl_;
    std::array<SDL_GPUStorageBufferReadWriteBinding, 8> bindings{};
    const auto count = static_cast<Uint32>(std::min<std::size_t>(readwrite_buffers.size(), bindings.size()));
    for (Uint32 i = 0; i < count; ++i) {
        auto* e = impl.buffers.get(readwrite_buffers[i]);
        if (!e) {
            GAMUT_LOG_ERROR("rhi", "compute pass read-write buffer {} invalid", i);
            return ComputePass(device_, nullptr);
        }
        bindings[i].buffer = e->buf;
        bindings[i].cycle = false;
    }
#if GAMUT_SDL_GPU_TIMESTAMPS
    SDL_GPUTimestampInfo ts{};
    SDL_GPUComputePassInfo info{};
    info.readwrite_storage_buffer_bindings = count ? bindings.data() : nullptr;
    info.num_readwrite_storage_buffer_bindings = count;
    info.timestamp_info = next_timestamp(&ts) ? &ts : nullptr;
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass2(static_cast<SDL_GPUCommandBuffer*>(cmd_), &info);
#else
    SDL_GPUComputePass* pass =
        SDL_BeginGPUComputePass(static_cast<SDL_GPUCommandBuffer*>(cmd_), nullptr, 0, count ? bindings.data() : nullptr, count);
#endif
    if (!pass) GAMUT_LOG_ERROR("rhi", "begin compute pass failed: {}", SDL_GetError());
    return ComputePass(device_, pass);
}

void CommandBuffer::blit(TextureHandle src, TextureHandle dst, Filter filter) {
    if (auto* gl = device_->impl_->gl.get()) return gl->blit(src, dst, filter);
    auto& impl = *device_->impl_;
    auto* s = impl.textures.get(src);
    auto* d = impl.textures.get(dst);
    if (!s || !d) return;
    SDL_GPUBlitInfo bi{};
    bi.source.texture = s->tex;
    bi.source.w = s->desc.width;
    bi.source.h = s->desc.height;
    bi.destination.texture = d->tex;
    bi.destination.w = d->desc.width;
    bi.destination.h = d->desc.height;
    bi.load_op = SDL_GPU_LOADOP_DONT_CARE;
    bi.filter = filter == Filter::Linear ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
    SDL_BlitGPUTexture(static_cast<SDL_GPUCommandBuffer*>(cmd_), &bi);
}

void CommandBuffer::submit() {
    if (!cmd_) return;
    if (auto* gl = device_->impl_->gl.get()) {
        gl->submit(false);
        if (device_->injected(GpuFailure::Submit)) device_->record_failure(GpuFailure::Submit, "injected failure");
        else device_->record_success(GpuFailure::Submit);
        cmd_ = nullptr;
        device_->stats_.frames_submitted++;
        return;
    }
    // The work still runs on an injected failure (a cancelled buffer cannot hold a swapchain
    // image); only the outcome is reported as a driver failure.
    // Windowed devices are already paced by the swapchain; only headless submits take a fence.
    auto* dev = static_cast<SDL_GPUDevice*>(device_->device_);
    auto& impl = *device_->impl_;
    auto* cb = static_cast<SDL_GPUCommandBuffer*>(cmd_);
    auto* timing = static_cast<Device::Impl::TimingBlock*>(end_timing());
    // A timed submit needs a fence for its readback, windowed or not.
    const bool paced = impl.windows.empty() || timing;
    SDL_GPUFence* fence = paced ? SDL_SubmitGPUCommandBufferAndAcquireFence(cb) : nullptr;
    const bool submitted = paced ? fence != nullptr : SDL_SubmitGPUCommandBuffer(cb);
    if (device_->injected(GpuFailure::Submit)) device_->record_failure(GpuFailure::Submit, "injected failure");
    else if (!submitted) device_->record_failure(GpuFailure::Submit, SDL_GetError());
    else device_->record_success(GpuFailure::Submit);
    cmd_ = nullptr;
    device_->stats_.frames_submitted++;
    if (fence) impl.in_flight.push_back({fence, timing});
    else if (timing) {
        timing->labels.clear(); // the submit failed: no results
        impl.timing_free.push_back(timing);
    }
    // Bound the queue (ADR-0249): wait for the oldest submit once more than kMaxSubmitsInFlight
    // are outstanding. Waiting lets SDL_GPU recycle that command buffer and its descriptor cache.
    while (impl.in_flight.size() > std::size_t{kMaxSubmitsInFlight}) {
        const auto oldest = impl.in_flight.front();
        impl.in_flight.pop_front();
        SDL_GPUFence* f = oldest.fence;
        if (!SDL_WaitForGPUFences(dev, true, &f, 1)) device_->record_failure(GpuFailure::Submit, SDL_GetError());
        impl.resolve_timing(dev, oldest.timing);
        SDL_ReleaseGPUFence(dev, f);
        device_->stats_.submit_throttle_waits++;
    }
    device_->stats_.submits_in_flight = static_cast<std::uint32_t>(impl.in_flight.size());
    for (auto h : impl.transient) {
        TextureEntry e;
        impl.textures.remove(h, e);
    }
    impl.transient.clear();
}

void CommandBuffer::submit_and_wait() {
    if (!cmd_) return;
    GAMUT_PROFILE_SCOPE("gpu.submit_and_wait");
    if (auto* gl = device_->impl_->gl.get()) {
        gl->submit(true);
        if (device_->injected(GpuFailure::Submit)) device_->record_failure(GpuFailure::Submit, "injected failure");
        else device_->record_success(GpuFailure::Submit);
        cmd_ = nullptr;
        device_->stats_.frames_submitted++;
        return;
    }
    auto* dev = static_cast<SDL_GPUDevice*>(device_->device_);
    auto* timing = static_cast<Device::Impl::TimingBlock*>(end_timing());
    SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(static_cast<SDL_GPUCommandBuffer*>(cmd_));
    cmd_ = nullptr;
    if (fence) {
        if (!SDL_WaitForGPUFences(dev, true, &fence, 1)) device_->record_failure(GpuFailure::Submit, SDL_GetError());
        device_->impl_->resolve_timing(dev, timing);
        SDL_ReleaseGPUFence(dev, fence);
        if (device_->injected(GpuFailure::Submit)) device_->record_failure(GpuFailure::Submit, "injected failure");
        else device_->record_success(GpuFailure::Submit);
    } else {
        device_->record_failure(GpuFailure::Submit, SDL_GetError());
        if (timing) {
            timing->labels.clear();
            device_->impl_->timing_free.push_back(timing);
        }
    }
    device_->stats_.frames_submitted++;
    auto& impl = *device_->impl_;
    for (auto h : impl.transient) {
        TextureEntry e;
        impl.textures.remove(h, e);
    }
    impl.transient.clear();
}

// ---- RenderPass ----------------------------------------------------------------------

void RenderPass::bind_pipeline(PipelineHandle pipeline) {
    if (auto* c = device_->impl_->capture.get()) {
        const auto it = device_->impl_->pipeline_names.find(Device::Impl::key(pipeline));
        c->pipeline = it != device_->impl_->pipeline_names.end() ? it->second : std::string{};
    }
    if (auto* gl = device_->impl_->gl.get()) return gl->bind_pipeline(pipeline);
    if (auto* p = device_->impl_->pipelines.get(pipeline)) SDL_BindGPUGraphicsPipeline(static_cast<SDL_GPURenderPass*>(pass_), p->pipe);
}
void RenderPass::set_viewport(const Viewport& vp) {
    if (auto* c = device_->impl_->capture.get()) {
        c->viewport = vp;
        c->viewport_set = true;
    }
    if (auto* gl = device_->impl_->gl.get()) return gl->set_viewport(vp);
    SDL_GPUViewport v{vp.x, vp.y, vp.width, vp.height, vp.min_depth, vp.max_depth};
    SDL_SetGPUViewport(static_cast<SDL_GPURenderPass*>(pass_), &v);
}
void RenderPass::set_scissor(const Rect& r) {
    if (auto* c = device_->impl_->capture.get()) {
        c->scissor = r;
        c->scissor_set = true;
    }
    if (auto* gl = device_->impl_->gl.get()) return gl->set_scissor(r);
    SDL_Rect rect{r.x, r.y, r.width, r.height};
    SDL_SetGPUScissor(static_cast<SDL_GPURenderPass*>(pass_), &rect);
}
void RenderPass::bind_vertex_buffer(std::uint32_t slot, BufferHandle buffer, std::uint32_t offset) {
    if (auto* c = device_->impl_->capture.get(); c && slot < 32) c->vertex_slots |= 1u << slot;
    if (auto* gl = device_->impl_->gl.get()) return gl->bind_vertex_buffer(slot, buffer, offset);
    if (auto* b = device_->impl_->buffers.get(buffer)) {
        SDL_GPUBufferBinding bind{b->buf, offset};
        SDL_BindGPUVertexBuffers(static_cast<SDL_GPURenderPass*>(pass_), slot, &bind, 1);
    }
}
void RenderPass::bind_index_buffer(BufferHandle buffer, IndexType type, std::uint32_t offset) {
    if (auto* c = device_->impl_->capture.get()) {
        c->index_buffer = true;
        c->index_type = type;
    }
    if (auto* gl = device_->impl_->gl.get()) return gl->bind_index_buffer(buffer, type, offset);
    if (auto* b = device_->impl_->buffers.get(buffer)) {
        SDL_GPUBufferBinding bind{b->buf, offset};
        SDL_BindGPUIndexBuffer(static_cast<SDL_GPURenderPass*>(pass_), &bind, type == IndexType::U16 ? SDL_GPU_INDEXELEMENTSIZE_16BIT : SDL_GPU_INDEXELEMENTSIZE_32BIT);
    }
}
void RenderPass::bind_texture(ShaderStage stage, std::uint32_t slot, TextureHandle texture, SamplerHandle sampler) {
    if (auto* c = device_->impl_->capture.get()) {
        DrawTextureBinding b;
        b.stage = stage;
        b.slot = slot;
        if (const TextureDesc* d = device_->describe(texture)) {
            b.name = d->name;
            b.width = d->width;
            b.height = d->height;
            b.format = d->format;
        }
        auto at = std::find_if(c->textures.begin(), c->textures.end(),
                               [&](const DrawTextureBinding& t) { return t.stage == stage && t.slot == slot; });
        if (at != c->textures.end()) *at = std::move(b);
        else {
            c->textures.push_back(std::move(b));
            std::sort(c->textures.begin(), c->textures.end(), [](const DrawTextureBinding& x, const DrawTextureBinding& y) {
                return x.stage != y.stage ? x.stage < y.stage : x.slot < y.slot;
            });
        }
    }
    if (auto* gl = device_->impl_->gl.get()) return gl->bind_texture(stage, slot, texture, sampler);
    auto* t = device_->impl_->textures.get(texture);
    auto* s = device_->impl_->samplers.get(sampler);
    if (!t || !s) {
        GAMUT_LOG_ERROR("rhi", "bind_texture: invalid texture or sampler handle (slot {})", slot);
        return;
    }
    SDL_GPUTextureSamplerBinding b{t->tex, *s};
    if (stage == ShaderStage::Vertex) SDL_BindGPUVertexSamplers(static_cast<SDL_GPURenderPass*>(pass_), slot, &b, 1);
    else SDL_BindGPUFragmentSamplers(static_cast<SDL_GPURenderPass*>(pass_), slot, &b, 1);
}
void RenderPass::bind_storage_buffer(ShaderStage stage, std::uint32_t slot, BufferHandle buffer) {
    if (auto* gl = device_->impl_->gl.get()) return gl->bind_storage_buffer(stage, slot, buffer);
    auto* b = device_->impl_->buffers.get(buffer);
    if (!b) return;
    SDL_GPUBuffer* buf = b->buf;
    if (stage == ShaderStage::Vertex) SDL_BindGPUVertexStorageBuffers(static_cast<SDL_GPURenderPass*>(pass_), slot, &buf, 1);
    else SDL_BindGPUFragmentStorageBuffers(static_cast<SDL_GPURenderPass*>(pass_), slot, &buf, 1);
}
void RenderPass::draw(std::uint32_t vertex_count, std::uint32_t instance_count, std::uint32_t first_vertex, std::uint32_t first_instance) {
    if (auto* c = device_->impl_->capture.get(); c && !c->draw(DrawKind::Draw, vertex_count, instance_count, first_vertex, 0, 0)) return;
    if (auto* gl = device_->impl_->gl.get()) return gl->draw(vertex_count, instance_count, first_vertex, first_instance);
    SDL_DrawGPUPrimitives(static_cast<SDL_GPURenderPass*>(pass_), vertex_count, instance_count, first_vertex, first_instance);
    device_->stats_.draw_calls++;
}
void RenderPass::draw_indexed(std::uint32_t index_count, std::uint32_t instance_count, std::uint32_t first_index, std::int32_t vertex_offset, std::uint32_t first_instance) {
    if (auto* c = device_->impl_->capture.get();
        c && !c->draw(DrawKind::Indexed, index_count, instance_count, first_index, vertex_offset, 0))
        return;
    if (auto* gl = device_->impl_->gl.get()) return gl->draw_indexed(index_count, instance_count, first_index, vertex_offset, first_instance);
    SDL_DrawGPUIndexedPrimitives(static_cast<SDL_GPURenderPass*>(pass_), index_count, instance_count, first_index, vertex_offset, first_instance);
    device_->stats_.draw_calls++;
}
void RenderPass::draw_indexed_indirect(BufferHandle buffer, std::uint32_t offset, std::uint32_t draw_count) {
    if (auto* c = device_->impl_->capture.get(); c && draw_count > 0 && !c->draw(DrawKind::Indirect, 0, 1, 0, 0, draw_count)) return;
    if (auto* gl = device_->impl_->gl.get()) return gl->draw_indexed_indirect(buffer, offset, draw_count);
    auto* b = device_->impl_->buffers.get(buffer);
    if (!b || draw_count == 0) return;
    SDL_DrawGPUIndexedPrimitivesIndirect(static_cast<SDL_GPURenderPass*>(pass_), b->buf, offset, draw_count);
    device_->stats_.draw_calls += draw_count;
    device_->stats_.indirect_draws += draw_count;
}
void RenderPass::end() {
    if (pass_ && device_->impl_->gl) {
        device_->impl_->gl->end_render_pass();
        pass_ = nullptr;
        return;
    }
    if (pass_) SDL_EndGPURenderPass(static_cast<SDL_GPURenderPass*>(pass_));
    pass_ = nullptr;
}

// ---- ComputePass ---------------------------------------------------------------------

void ComputePass::bind_pipeline(ComputePipelineHandle pipeline) {
    if (!pass_) return;
    if (auto* p = device_->impl_->compute_pipelines.get(pipeline))
        SDL_BindGPUComputePipeline(static_cast<SDL_GPUComputePass*>(pass_), *p);
}
void ComputePass::bind_storage_buffer(std::uint32_t slot, BufferHandle buffer) {
    if (!pass_) return;
    auto* b = device_->impl_->buffers.get(buffer);
    if (!b) return;
    SDL_GPUBuffer* buf = b->buf;
    SDL_BindGPUComputeStorageBuffers(static_cast<SDL_GPUComputePass*>(pass_), slot, &buf, 1);
}
void ComputePass::bind_texture(std::uint32_t slot, TextureHandle texture, SamplerHandle sampler) {
    if (!pass_) return;
    auto* t = device_->impl_->textures.get(texture);
    auto* s = device_->impl_->samplers.get(sampler);
    if (!t || !s) return;
    SDL_GPUTextureSamplerBinding b{t->tex, *s};
    SDL_BindGPUComputeSamplers(static_cast<SDL_GPUComputePass*>(pass_), slot, &b, 1);
}
void ComputePass::dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    if (!pass_) return;
    if (x == 0 || y == 0 || z == 0) return;
    SDL_DispatchGPUCompute(static_cast<SDL_GPUComputePass*>(pass_), x, y, z);
    device_->stats_.dispatches++;
}
void ComputePass::end() {
    if (pass_) SDL_EndGPUComputePass(static_cast<SDL_GPUComputePass*>(pass_));
    pass_ = nullptr;
}

} // namespace gamut::rhi
