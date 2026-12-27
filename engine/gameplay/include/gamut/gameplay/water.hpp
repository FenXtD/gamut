// SPDX-License-Identifier: Apache-2.0
// Water volumes (ADR-0095): a level body of water, turned by its entity's yaw (ADR-1345), whose
// surface is a sum of Gerstner waves, or an FFT ocean spectrum (ADR-0261). The same waves drive rendering
// (render::WaterSurface), Jolt buoyancy and script queries, so floating objects ride the waves
// the player sees.
#pragma once

#include "gamut/core/math.hpp"
#include "gamut/core/ocean.hpp"
#include "gamut/scene/scene.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace gamut::gameplay {

using scene::Entity;

// Gerstner: four analytic waves derived from the primary one (ADR-0095). Spectrum: a Phillips
// spectrum of N x N waves evaluated by FFT on a tile that repeats every spectrum_tile metres
// (ADR-0261); wave_height is then the significant wave height, wavelength the spectrum's peak,
// wave_direction the wind and steepness the choppiness (x 2).
enum class WaveModel : std::uint8_t { Gerstner, Spectrum };

// Authored on an entity: the surface rests at the entity's world Y, centred on its world XZ
// (rotation and scale are ignored; waves are defined in world space so adjacent volumes match).
struct WaterComponent {
    math::Vec2 size{50, 50};                          // metres along X and Z
    math::Color shallow_color{0.6f, 0.9f, 0.85f, 1};  // tint of light passing through clear water
    math::Color deep_color{0.01f, 0.09f, 0.13f, 1};   // colour of the water body itself
    float clarity{4.0f};          // metres of water before the bottom fades into deep_color (Beer-Lambert)
    float wave_height{0.5f};      // crest-to-trough height of the primary wave, metres
    float wavelength{12.0f};      // primary wavelength, metres
    float wave_direction{30.0f};  // degrees from +X towards +Z
    float steepness{0.45f};       // 0 = sine waves .. 1 = sharp crests (Gerstner Q)
    float wave_speed{1.0f};       // multiplier on deep-water dispersion speed
    float foam{0.6f};             // shoreline and crest foam amount
    float refraction{0.035f};     // screen-space distortion of what lies below
    float roughness{0.06f};       // surface micro roughness (sun highlight width)
    std::int32_t resolution{128}; // grid cells per side of the rendered surface (16..512)
    float density{1000.0f};       // kg/m^3 for buoyancy (1000 fresh water, 1025 sea water)
    float linear_drag{0.5f};      // Jolt fluid drag factors
    float angular_drag{0.05f};
    float damping{1.5f};          // 1/s linear damping while submerged (wave radiation; settles bobbing)
    math::Vec2 current{0, 0};     // flow velocity on XZ, m/s (pushes floating bodies)
    bool visible{true};
    WaveModel waves{WaveModel::Gerstner};
    float spectrum_tile{100.0f};             // metres; the spectrum repeats with this period
    std::int32_t spectrum_resolution{64};    // waves per side (16..256, power of two)
    std::int32_t spectrum_seed{1};
};

// The component's ocean spectrum settings (ADR-0261).
[[nodiscard]] ocean::SpectrumDesc spectrum_desc(const WaterComponent& water);

inline constexpr std::size_t kWaterWaves = 4;

// One Gerstner wave, ready for evaluation: theta = k * dot(direction, xz) - phase.
struct WaterWave {
    math::Vec2 direction{1, 0}; // unit
    float k{0};                 // 2 pi / wavelength
    float omega{0};             // angular frequency, rad/s
    float amplitude{0};         // metres
    float q{0};                 // horizontal displacement factor (steepness / (k A N))
    float phase{0};             // omega * time, wrapped to [0, 2 pi)
};
using WaterWaves = std::array<WaterWave, kWaterWaves>;

// The component's wave set at `time` seconds (phases wrapped in double precision).
[[nodiscard]] WaterWaves water_waves(const WaterComponent& water, double time);

struct WaveSample {
    float height{0};       // above the rest level
    math::Vec3 normal{0, 1, 0};
    float jacobian{1};     // < 1 where the surface compresses (crests; foam)
};
// Surface at world `xz` (accounts for the horizontal Gerstner displacement by fixed-point
// inversion, so the result is the height of the displaced surface above that point).
[[nodiscard]] WaveSample sample_waves(const WaterWaves& waves, math::Vec2 xz);

struct WaterQuery {
    Entity water;
    float surface{0};      // world height of the surface above the point
    math::Vec3 normal{0, 1, 0};
    float depth{0};        // surface - point.y (> 0 below the surface)
    math::Vec3 current{0, 0, 0};
};
// The water volume containing the point's XZ whose surface is nearest, or nothing.
[[nodiscard]] std::optional<WaterQuery> query_water(scene::Scene& scene, math::Vec3 point);

// Seconds of simulated water time (advanced by the gameplay.water system in FixedUpdate).
[[nodiscard]] double water_time(scene::Scene& scene);
void advance_water_time(scene::Scene& scene, float dt);
void set_water_time(scene::Scene& scene, double time);

struct WaterVolume {
    Entity entity;
    math::Vec3 center;      // rest surface centre
    math::Vec2 half_extent; // along the volume's local X and Z
    float yaw{0};           // radians about +Y from the entity's rotation (pitch and roll ignored)
    float max_height{0};    // largest crest above rest
    const WaterComponent* water{nullptr};
    WaterWaves waves;                          // all zero for a spectrum
    std::shared_ptr<const ocean::Field> ocean; // WaveModel::Spectrum: the tile at the water time
};
// The plane that best fits the surface over a footprint of half size `half` (world X and Z)
// centred on `xz`: least squares through the centre and the four corners, so a body as long as
// a wave no longer pitches with the slope under its middle. The height is the plane's at `xz`;
// an axis under 5 cm keeps the exact slope there. The Jacobian is the centre's, and
// `center_height` (when given) receives the exact surface height at `xz`.
[[nodiscard]] WaveSample sample_volume_plane(const WaterVolume& volume, math::Vec2 xz, math::Vec2 half,
                                             float* center_height = nullptr);
// World `xz` in the volume's local frame (metres from its centre along its yawed X and Z).
[[nodiscard]] math::Vec2 volume_local(const WaterVolume& volume, math::Vec2 xz) noexcept;
// Whether world `xz` lies inside the volume's (possibly yawed) rectangle.
[[nodiscard]] bool volume_contains(const WaterVolume& volume, math::Vec2 xz) noexcept;
// The volume's surface at world `xz` (Gerstner waves or the ocean field).
[[nodiscard]] WaveSample sample_volume(const WaterVolume& volume, math::Vec2 xz);
// The ocean tile of a spectrum volume at `time`, cached per entity (the spectrum is rebuilt when
// its settings change, the tile when the time does). Null for Gerstner water.
[[nodiscard]] std::shared_ptr<const ocean::Field> water_ocean(scene::Scene& scene, Entity entity,
                                                              const WaterComponent& water, double time);
// All visible-or-not water volumes with their waves at the current water time.
[[nodiscard]] std::vector<WaterVolume> water_volumes(scene::Scene& scene);

void register_water_components();

} // namespace gamut::gameplay
