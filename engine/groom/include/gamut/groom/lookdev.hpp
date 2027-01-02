#pragma once
// Offline hair look development render on the CPU (ADR-2661).
//
// The far-hair raster (raster.hpp, ADR-2315) answers one question: how much hair covers a pixel
// when strands are much thinner than it. It blends every strand in a pixel to one mean colour
// with no order and no shadows, which is right for a 20-pixel head and wrong for a close-up:
// a close-up is decided by which strand is in front, by the light dying inside the hair volume,
// and by the two highlights a fibre throws.
//
// This renderer is the close-up reference that review renders, thumbnails and the style gallery
// use. It follows what the production real-time strand renderers do, on the CPU:
//
// 1. Deep opacity maps (Kim and Neumann 2001; Unreal's voxelised transmittance and Frostbite's
//    deep opacity maps are the same quantity) from every light: the nearest hair per texel and the
//    fibre count in depth layers behind it, so each strand point and each skin point reads how
//    many fibres lie between it and the light. Opaque meshes also cast an ordinary depth shadow.
// 2. Strand points are shaded with the Chiang 2016 fibre BSDF (fibre_bsdf.hpp; R, TT, TRT and the
//    residual lobe, absorption inverted from the strand colour), light attenuated by the deep
//    opacity map, plus a forward-scattered multiple-scattering term after Zinke et al. 2008's
//    dual scattering: light that reaches deep into the volume is spread and tinted by the hair.
//    A dome of soft sky lights, each with its own deep opacity map, replaces ambient occlusion:
//    hair under hair and the scalp under it darken for the same reason they do in reality.
// 3. Strands are drawn as Catmull-Rom curves, each segment as an anti-aliased ribbon whose pixel
//    coverage is box-filtered across its width (sub-pixel fibres keep their true share), into
//    per-pixel fragment lists that are depth sorted and composited front to back. Meshes are
//    rasterised with smooth normals, supersampled, and lit by the same lights and shadows.
//
// It is a reference, not a real-time path: a 1024 px close-up of 30 000 strands takes seconds.
#include "gamut/core/math.hpp"
#include "gamut/groom/groom.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace gamut::groom {

struct LookdevMesh {
    std::span<const math::Vec3> positions;
    std::span<const std::uint32_t> indices; // triangles
    std::span<const math::Vec3> colors;     // optional per-vertex albedo (linear); else `albedo`
    math::Vec3 albedo{0.6f, 0.45f, 0.38f};
    float wrap{0.35f};       // diffuse wrap: light bleeding past the terminator (skin ~0.35)
    float specular{0.04f};   // a broad, dim sheen (skin oil)
    float roughness{0.45f};
    math::Vec3 subsurface{0.9f, 0.25f, 0.12f}; // tint of the light bled past the terminator
};

struct LookdevLight {
    math::Vec3 direction{0.0f, -1.0f, 0.0f}; // direction light travels
    math::Vec3 color{1.0f, 1.0f, 1.0f};       // irradiance (linear)
    bool shadows{true};
};

struct LookdevSettings {
    std::uint32_t width{768};
    std::uint32_t height{768};
    std::uint32_t supersample{2};          // mesh supersampling per axis (hair coverage is analytic)
    std::uint32_t shadow_resolution{1536}; // deep opacity and depth map size for the key lights
    std::uint32_t dome_resolution{384};    // the same for each dome light
    std::uint32_t dome_lights{10};         // soft sky lights over the upper hemisphere (0: flat ambient)
    math::Vec3 sky{0.34f, 0.36f, 0.42f};     // dome radiance, zenith
    math::Vec3 ground{0.10f, 0.09f, 0.085f}; // flat ambient from below
    math::Vec3 background_top{0.055f, 0.055f, 0.068f};
    math::Vec3 background_bottom{0.018f, 0.018f, 0.024f};
    float fibre_opacity{0.55f};   // optical depth one fibre crossing adds in the shadow maps
    float beta_m{0.28f};          // fibre BSDF longitudinal roughness
    float beta_n{0.38f};          // azimuthal roughness
    float cuticle_tilt{0.045f};   // radians (about 2.5 degrees)
    float multiple_scatter{1.0f}; // weight of the dual-scattering term
    float exposure{1.0f};
    float subdivide_pixels{3.0f}; // Catmull-Rom pieces so no drawn segment is longer than this
    bool tonemap{true};           // filmic curve before sRGB; off writes clamped linear
    unsigned threads{0};          // 0: hardware concurrency
};

struct LookdevImage {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::vector<math::Vec3> rgb;   // display-referred, 0..1 (sRGB encoded)
    std::vector<float> hair_alpha; // hair coverage per pixel
};

struct LookdevStats {
    std::uint64_t fragments{0};
    std::uint64_t segments{0};
    std::uint32_t shadow_maps{0};
    double seconds{0.0};
};

// Renders `strands` (points xyz + width in w, colours and appearance as deform_strands writes)
// over `meshes` with a perspective camera (`view_proj` world to clip, depth 0..1, `eye`).
LookdevStats render_lookdev(const StrandBuffer& strands, std::span<const LookdevMesh> meshes,
                            const math::Mat4& view_proj, math::Vec3 eye, std::span<const LookdevLight> lights,
                            const LookdevSettings& settings, LookdevImage& out);
// Several layers at once (scalp, brows, lashes, beard...), each with its own point count.
LookdevStats render_lookdev(std::span<const StrandBuffer> layers, std::span<const LookdevMesh> meshes,
                            const math::Mat4& view_proj, math::Vec3 eye, std::span<const LookdevLight> lights,
                            const LookdevSettings& settings, LookdevImage& out);

// A three-point portrait rig like the MIMIC reference sheet: a warm key from the upper right,
// a cool fill from the left and a strong rim from behind, relative to `forward` (the face).
std::vector<LookdevLight> portrait_lights(math::Vec3 forward = {0.0f, 0.0f, 1.0f});

// Binary PPM (P6) of the display-referred image. Returns false if the file cannot be written.
bool write_ppm(const LookdevImage& image, const std::string& path);

} // namespace gamut::groom
