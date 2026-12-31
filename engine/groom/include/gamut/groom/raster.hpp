#pragma once
// Software raster for far, dense hair (ADR-2315).
//
// A head of hair seen from a distance is hundreds of thousands of strands, each much thinner than
// a pixel. Drawn as ribbons, every one of them is a degenerate triangle pair that the hardware
// rasterizer either drops or widens and dithers. This raster draws each segment as an
// anti-aliased line (Wu stepping along the major axis) whose per-pixel coverage is the strand's
// true width in pixels, so a thousand strands each covering 1/50 of a pixel add up to the
// opacity a real head of hair has at that distance.
//
// Coverage is accumulated as optical density (the sum of -ln(1 - a)), which is order
// independent and turns into opacity 1 - exp(-density) at resolve. Colour is the
// coverage-weighted mean of the shaded fragments. Both are plain sums, so the GPU version of
// this pass accumulates them with integer atomics in fixed point and gets the same image.
//
// This is the reference the GPU pass is tested against, and the fallback for tools that
// render on the CPU (thumbnails, the groom-fit reports).

#include "gamut/core/math.hpp"
#include "gamut/groom/groom.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace gamut::groom {

struct RasterCamera {
    math::Mat4 view_proj;       // world to clip, depth 0 (near) .. 1 (far)
    math::Vec3 eye{};           // world position, for the view direction in shading
    float focal_pixels{1.0f};   // pixels per metre at distance 1: proj[1][1] * height / 2
    std::uint32_t width{0};
    std::uint32_t height{0};
};

// Builds the camera from a view and a perspective projection (math::Mat4::perspective).
[[nodiscard]] RasterCamera make_raster_camera(const math::Mat4& view, const math::Mat4& proj, math::Vec3 eye,
                                              std::uint32_t width, std::uint32_t height);

// Far-hair shading: Kajiya-Kay diffuse and a shifted primary highlight. Far hair is a handful of
// pixels; the full fibre BSDF (ADR-0974) is not worth its cost there.
struct RasterLight {
    math::Vec3 direction{0.0f, -1.0f, 0.0f}; // the direction light travels
    math::Vec3 color{1.0f, 1.0f, 1.0f};
    float ambient{0.25f};
    float specular{0.3f};
    float shininess{40.0f};
};

struct StrandRaster {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::vector<float> density;           // sum of -ln(1 - coverage)
    std::vector<float> weight;            // sum of coverage
    std::vector<math::Vec3> radiance;     // sum of coverage * shaded colour
    std::vector<float> depth;             // nearest fragment depth, 1 where empty

    void clear(std::uint32_t w, std::uint32_t h);
    [[nodiscard]] float opacity(std::uint32_t x, std::uint32_t y) const noexcept;
    // The resolved colour (not premultiplied); black where nothing was drawn.
    [[nodiscard]] math::Vec3 color(std::uint32_t x, std::uint32_t y) const noexcept;
    // Total opacity over the image, a cheap measure of how much hair was drawn.
    [[nodiscard]] float coverage_sum() const noexcept;
};

struct RasterStats {
    std::uint32_t segments{0};  // segments drawn
    std::uint32_t culled{0};    // behind the near plane or outside the image
    std::uint32_t fragments{0}; // pixel writes
};

// Coverage one fragment can add is capped below 1, so density stays finite.
inline constexpr float kMaxFragmentCoverage = 0.999f;

// Accumulates the strands into `out` (which must already be cleared to the camera's size).
// `scene_depth`, when not empty, is the opaque depth (width * height, 0..1); fragments behind it
// are dropped, which is the depth test the composite relies on.
RasterStats raster_strands(const StrandBuffer& strands, const RasterCamera& camera, const RasterLight& light,
                           StrandRaster& out, std::span<const float> scene_depth = {});

// The far-hair switch: a layer goes to the raster when its strands are thinner than
// `max_pixels` on screen at `distance` metres. Callers use the layer's root width.
[[nodiscard]] float strand_pixels(float width, float distance, float focal_pixels) noexcept;

} // namespace gamut::groom
