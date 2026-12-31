// SPDX-License-Identifier: Apache-2.0
// Groom scene component (ADR-0370): a strand groom rendered and simulated by the runtime. It grows
// either on a procedural head at the entity (put it on a character's head joint entity), or, with
// `surface = Mesh` (ADR-0974), on the entity's own skinned mesh: the triangles skinned to
// `bind_joint` and its children, with every root bound to its triangle so the hair follows the
// skin (jaw, brows, neck) instead of one head transform.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/groom/groom.hpp"
#include "gamut/groom/simulation.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace gamut::groom {

enum class GroomSurface : std::uint8_t { Head, Mesh };

struct GroomComponent {
    bool enabled{true};
    GroomSurface surface{GroomSurface::Head};
    // Comma-separated regions: scalp, eyebrows, eyelashes, moustache, beard, sideburns, body.
    std::string regions{"scalp, eyebrows, eyelashes"};
    std::uint32_t seed{1};
    float head_radius{0.11f};    // metres, of the procedural head the groom grows on (surface Head)
    std::string bind_joint{"Head"}; // surface Mesh: grow on triangles skinned to this joint (and its children)
    float bind_weight{0.5f};     // surface Mesh: least skin weight on that joint for a triangle to grow hair
    math::Vec3 face_forward{0, 0, 1}; // surface Mesh: the way the face looks in mesh space (glTF faces +Z)
    float length_scale{1.0f};    // scales every region's length
    float density_scale{1.0f};   // scales strands per cm^2 (and so the strand count)
    float width_scale{1.0f};
    math::Color root_color{0.045f, 0.032f, 0.024f, 0.0f}; // alpha 0 keeps each region's preset colour
    math::Color tip_color{0.075f, 0.055f, 0.04f, 0.0f};
    float curl{0.0f};            // curl radius, millimetres
    bool simulate{true};
    Solver solver{Solver::Guides}; // ADR-1911: guides (fast DFTL) or rods (Cosserat rods in physical units)
    float stiffness{1.0f};       // scales the global and local stiffness
    math::Vec3 wind{0, 0, 0};    // m/s, world space
    float scene_wind{1.0f};      // ADR-0999: how much the scene wind and wind zones move this hair (0 = only `wind`)
    float wind_eddy{0.3f};       // ADR-1126: eddies travelling with the wind, RMS fraction of its speed (0 = uniform)
    float volume{0.7f};          // ADR-1129: how strongly packed hair pushes back to its rest volume (0 = off)
    float gravity{1.0f};         // scales -9.81 m/s^2
    float quality{1.0f};         // LOD bias: 2 keeps full detail twice as far, 0.5 half as far
    float sim_pixels{24.0f};     // below this projected head height (px) hair follows its rest pose; 0 = always simulate
    float roughness{0.35f};
    float shift{0.05f};          // cuticle tilt (radians-ish) of the hair highlights
    float scatter{0.6f};         // light let through the strands
    friend bool operator==(const GroomComponent&, const GroomComponent&) = default;
};

// Registers the "Groom" component schema (idempotent).
void register_components();

// The regions named in `list` (unknown names are skipped; empty means none).
[[nodiscard]] std::vector<Region> parse_regions(std::string_view list);

// Builds the groom the component describes, grown on make_head_surface(head_radius) with
// region_mask() per region. Deterministic for a given component.
[[nodiscard]] Groom build_component_groom(const GroomComponent& c);

// The same on a given surface (ADR-0974), for example the head of a character mesh picked with
// select_surface: region masks come from a sphere fitted to the surface and `forward` (the way
// the face looks), and the presets scale with that sphere's radius. Each layer's guides carry
// their triangle on `surface`, ready for bind_layer. `head` receives the fitted sphere.
// With `eyes` (ADR-1506) the brows and lashes are placed from the eye centres (eye_region_mask).
[[nodiscard]] Groom build_surface_groom(const GroomComponent& c, const Surface& surface, math::Vec3 forward,
                                        Sphere* head = nullptr, const Eyes* eyes = nullptr);

// Level of detail for a groom whose head covers `pixels` of screen height (ADR-0370): the
// strand fraction falls with the square of the size (constant coverage per pixel) and the
// segment count linearly, both scaled by `quality`.
[[nodiscard]] Lod select_lod(float pixels, float quality, std::uint32_t full_segments);
// The same for a layer's style (ADR-1120): a curl the screen resolves (its helix wider than about
// a pixel, for a head 0.23 m tall) keeps enough segments for 6 points per turn, so coils do not
// alias into zig-zags when the plain size rule would drop them.
[[nodiscard]] Lod select_lod(float pixels, float quality, const Style& style);

// Simulation level of detail (ADR-0995). Full below kSimHalfPixels of head height becomes Half
// (half the substeps, same stiffness per frame) and below `rest_pixels` Rest (the guides follow
// their rest pose under the roots, no dynamics). Both thresholds are scaled by `quality`, and a
// tier is left only once the head is 25 % past its threshold, so a groom at the boundary does
// not flicker between tiers.
enum class SimLod : std::uint8_t { Full, Half, Rest };
inline constexpr float kSimHalfPixels = 100.0f;
[[nodiscard]] SimLod select_sim_lod(float pixels, float quality, float rest_pixels, SimLod previous);
// `s` for a tier: Half halves the substeps (at least one) and compounds the per-substep stiffness
// pulls so a frame pulls as far (1 - (1 - k)^(n / n')); Rest sets kinematic.
[[nodiscard]] SimSettings sim_lod_settings(SimSettings s, SimLod lod);

} // namespace gamut::groom
