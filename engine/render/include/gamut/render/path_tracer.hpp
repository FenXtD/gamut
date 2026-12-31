// SPDX-License-Identifier: Apache-2.0
// Reference path tracer (ADR-2420): progressive Monte Carlo renders of a LightmapScene through a
// pinhole camera, on the GPU (SDL_GPU compute over a BVH, `path_trace.comp`) and on the CPU.
//
// It is the engine's ground truth for lighting: the GI, reflection and lightmap tests compare
// against it, and `gamut pathtrace` renders a scene with it. Both tracers walk the same BVH
// (render::bvh, shared with the lightmapper), draw the same random numbers (a PCG hash of pixel,
// sample and seed) and evaluate the same light model, so a GPU render and a CPU render of the
// same scene agree to within floating-point noise, sample for sample.
//
// Light model: two-sided surfaces (LightmapInstance::albedo times its texture, sampled nearest with
// wrap on both tracers, ADR-2424), emissive surfaces found by bounce rays, and next-event
// estimation of every LightmapLight with shadow rays: punctual lights with the shader's range
// falloff, spot cones and area rectangles sampled at one random point per light per bounce. Rays
// that leave the scene see LightmapSky's analytic gradient, or, when `radiance` is set (an HDR
// environment), a 256x128 equirect table of it read nearest on both tracers. Output is linear radiance, not exposed or tonemapped.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/render/image.hpp"
#include "gamut/render/lightmap.hpp"
#include "gamut/rhi/rhi.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace gamut::jobs {
class JobSystem;
}

namespace gamut::render {

struct PathTraceCamera {
    math::Vec3 position{0, 1, 5};
    math::Vec3 target{0, 1, 0};
    math::Vec3 up{0, 1, 0};
    float fov_y{0.9f}; // vertical field of view, radians
};

struct PathTraceSettings {
    std::uint32_t width{256}, height{256};
    std::uint32_t samples{64}; // samples per pixel in total
    std::uint32_t bounces{4};  // diffuse bounces after the camera hit (0 = direct light only)
    std::uint64_t seed{0x5eed};
    // Importance-sample an HDR sky table (ADR-2444): one sky direction per hit drawn by
    // luminance, combined with bounce rays by multiple importance sampling. Off draws the same
    // random numbers as before ADR-2444; the analytic sky is never importance-sampled.
    bool sky_sampling{true};
    PathTraceCamera camera;
};

// The scene flattened for tracing: the BVH's nodes and triangles in traversal order, each
// triangle with its world-space vertex normals and instance. Built once per scene; both tracers
// read it.
struct PathTraceGeometry {
    struct Node {
        math::Vec3 bmin;
        std::uint32_t first{0}; // leaf: first triangle; inner: right child (left = this + 1)
        math::Vec3 bmax;
        std::uint32_t count{0}; // triangles in a leaf, 0 for inner nodes
    };
    struct Triangle {
        math::Vec3 v0, e1, e2;
        math::Vec3 n0, n1, n2; // world-space vertex normals
        math::Vec2 uv0, uv1, uv2;
        std::uint32_t instance{0};
    };
    std::vector<Node> nodes;
    std::vector<Triangle> triangles;
    math::Aabb bounds{};
    float epsilon{1e-4f}; // ray offset, scaled to the scene's size like the lightmapper's
};
[[nodiscard]] PathTraceGeometry build_path_trace_geometry(const LightmapScene& scene);

struct PathTraceStats {
    std::uint32_t samples{0};   // samples per pixel accumulated
    std::uint64_t triangles{0}; // triangles traced
    std::uint32_t nodes{0};     // BVH nodes
    std::uint32_t textures{0};  // GPU: albedo textures uploaded
    std::uint32_t mean_colour_textures{0}; // GPU: textures past the budget, traced as their mean
    double trace_ms{0};
};

// First-hit feature images for denoising (ADR-2433), traced on the CPU from the settings'
// camera (primary rays only, a 2 x 2 grid per pixel, so cheap next to the render). `albedo` holds
// the surface colour (diffuse albedo x texture, plus specular F0; 1 on sky pixels); `normal`
// holds the world shading normal in xyz (0 on sky) and the hit distance in w (0 on sky). They
// match a render of the same scene and settings by either tracer.
struct PathTraceAovs {
    ImageF albedo;
    ImageF normal;
};
[[nodiscard]] Result<PathTraceAovs> path_trace_aovs(const LightmapScene& scene, const PathTraceSettings& settings,
                                                    jobs::JobSystem* jobs = nullptr);

// Variance-guided edge-avoiding a-trous denoiser (ADR-2433, after SVGF's spatial filter):
// `iterations` passes of a 5 x 5 wavelet kernel over the demodulated colour (colour / albedo),
// stopped by normal and depth differences and by luminance differences larger than the noise.
// `variance` is the tracers' optional per-pixel variance of the mean luminance (x; w = samples
// per pixel); with fewer than 4 samples, or none given, the noise is estimated from neighbouring
// pixels instead. Biased: it trades noise for blur, so it is for previews and low-sample stills,
// not for comparisons against ground truth.
struct PathTraceDenoiseSettings {
    std::uint32_t iterations{3};    // 0..8; the kernel reaches 2^(iterations+1) pixels
    float sigma_luminance{4.0f};    // luminance differences allowed, in standard deviations
    float sigma_normal{128.0f};     // exponent on N.N'
    float sigma_depth{0.05f};       // relative depth difference, times the tap spacing
};
[[nodiscard]] Result<ImageF> path_trace_denoise(const ImageF& color, const PathTraceAovs& aovs, const ImageF* variance = nullptr,
                                                const PathTraceDenoiseSettings& settings = {}, jobs::JobSystem* jobs = nullptr);

// CPU reference: `settings.samples` per pixel, spread over `jobs` when given (the image does not
// depend on the thread count). Fails on a zero-sized image.
// `variance` (optional) receives the per-pixel variance of the mean luminance (x; w = samples).
[[nodiscard]] Result<ImageF> path_trace_cpu(const LightmapScene& scene, const PathTraceSettings& settings,
                                            jobs::JobSystem* jobs = nullptr, PathTraceStats* stats = nullptr,
                                            ImageF* variance = nullptr);

// GPU tracer. upload() sends a scene's geometry, materials and lights; accumulate() adds samples
// to the running image (each call is one compute dispatch per sample, so callers can spread a
// render over frames); image() reads back the average so far. Needs compute shaders
// (DeviceCapabilities::compute) and the built-in `path_trace.comp`.
class GpuPathTracer {
public:
    [[nodiscard]] static Result<std::unique_ptr<GpuPathTracer>> create(rhi::Device& device);
    ~GpuPathTracer();
    GpuPathTracer(const GpuPathTracer&) = delete;
    GpuPathTracer& operator=(const GpuPathTracer&) = delete;

    // Replaces the scene and clears the image. The settings' size, camera, bounces and seed are
    // kept for the following accumulate() calls; `samples` is ignored here.
    [[nodiscard]] Status upload(const LightmapScene& scene, const PathTraceSettings& settings);
    // Moves the camera (or changes bounces or seed) and clears the image; same size only.
    [[nodiscard]] Status set_view(const PathTraceSettings& settings);
    void reset();
    // Adds `samples` samples per pixel and waits for the GPU.
    [[nodiscard]] Status accumulate(std::uint32_t samples);
    // The mean radiance; `variance` (optional) as path_trace_cpu's.
    [[nodiscard]] Result<ImageF> image(ImageF* variance = nullptr);
    [[nodiscard]] std::uint32_t samples() const noexcept { return samples_; }
    [[nodiscard]] const PathTraceStats& stats() const noexcept { return stats_; }

private:
    explicit GpuPathTracer(rhi::Device& device) : device_(device) {}
    void release_scene();
    rhi::Device& device_;
    rhi::ComputePipelineHandle pipeline_{};
    rhi::BufferHandle nodes_{}, triangles_{}, materials_{}, lights_{}, sky_buffer_{}, textures_{}, accum_{};
    bool sky_table_{false};
    bool sky_sampled_{false}; // the table has its CDFs (ADR-2444)
    PathTraceSettings settings_{};
    LightmapSky sky_{};
    std::uint32_t node_count_{0}, triangle_count_{0}, light_count_{0};
    std::uint32_t samples_{0};
    float epsilon_{1e-4f};
    PathTraceStats stats_{};
};

// An 8-bit sRGB view of a linear render (ADR-2423): radiance x 2^exposure, then the fitted
// ACES curve (Narkowicz 2015) when `aces`, else clamped, then sRGB-encoded; alpha 255. NaN
// pixels come out black.
[[nodiscard]] Image path_trace_display(const ImageF& image, float exposure_ev = 0.0f, bool aces = true);

// The random numbers both tracers draw: a PCG hash (Jarzynski & Olano 2020). Exposed for tests.
[[nodiscard]] std::uint32_t path_trace_hash(std::uint32_t v) noexcept;

} // namespace gamut::render
