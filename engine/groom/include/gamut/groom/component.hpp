// SPDX-License-Identifier: Apache-2.0
// Groom scene component (ADR-0370): a strand groom rendered and simulated by the runtime. It grows
// either on a procedural head at the entity (put it on a character's head joint entity), or, with
// `surface = Mesh` (ADR-0974), on the entity's own skinned mesh: the triangles skinned to
// `bind_joint` and its children, with every root bound to its triangle so the hair follows the
// skin (jaw, brows, neck) instead of one head transform.
#pragma once
#include "gamut/core/hash.hpp"
#include "gamut/core/math.hpp"
#include "gamut/groom/groom.hpp"
#include "gamut/groom/rig.hpp"
#include "gamut/groom/simulation.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace gamut::groom {

struct FitReport;
struct LandmarkPairs;

enum class GroomSurface : std::uint8_t { Head, Mesh };

// Where a groom's hair rig comes from (ADR-1918). None: no art-directed animation. Auto: joint
// chains built through the simulated layers' guides (auto_rig), posed by `rig_sway` and
// `rig_bend`. Skeleton (surface Mesh): the skin joints named `rig_bones...` drive the scalp, so
// hair keyed in a DCC tool plays with the character's animation clips.
// File (ADR-1931): the joints and keyed clips stored with the layer in the `asset` .vgroom; the
// clip named `rig_clip` plays (empty: the first) on the groom's animation clock.
enum class HairRigSource : std::uint8_t { None, Auto, Skeleton, File };

struct GroomComponent {
    bool enabled{true};
    GroomSurface surface{GroomSurface::Head};
    // Comma-separated regions: scalp, eyebrows, eyelashes, moustache, beard, sideburns, body.
    std::string regions{"scalp, eyebrows, eyelashes"};
    // ADR-1929: an authored groom (.vgroom, path in assets/) drawn instead of grown regions. Its
    // guides are bound to this component's surface (the procedural head or the skinned mesh) by
    // their roots; regions, seed, length_scale and curl are then unused, while density_scale,
    // width_scale and the colours still apply. Empty: grow `regions`.
    std::string asset;
    // ADR-2306: the model the `asset` was authored on (surface Mesh). Its triangles skinned to
    // `bind_joint` are the source head, and the groom is fitted onto this entity's head with
    // fit_groom (ADR-2305), so its volume follows the new head's shape instead of only re-rooting.
    // Nil: bind by the roots alone.
    Uuid source_head{};
    std::uint32_t source_head_mesh{0}; // mesh index within `source_head`
    // ADR-2310: landmark pairs (JSON, path in assets/, parse_landmarks) for a `source_head` of
    // another topology: source points on that head and where each lands on this one, mesh space.
    // Empty: heads of another topology bind by the roots alone.
    std::string landmarks;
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
    // Art-directed animation (ADR-1918, hair rigs ADR-1916). The pose is the simulation's shape
    // target; `animation_root` and `animation_tip` pin points to it, from 1 at the root to the tip
    // value (1 follows exactly, 0 only pulls through the stiffness).
    HairRigSource rig{HairRigSource::None};
    std::uint32_t rig_chains{12};  // Auto: joint chains (clusters of guides)
    std::uint32_t rig_joints{6};   // Auto: joints per chain
    std::string rig_bones{"hair"}; // Skeleton: skin joints whose names start with this (case-insensitive)
    float animation_root{1.0f};
    float animation_tip{0.0f};
    float rig_sway{0.0f};          // Auto: swing amplitude at the tips, radians (live)
    float rig_sway_rate{0.5f};     // Auto: swings per second (live)
    math::Vec3 rig_bend{0, 0, 0};  // Auto: every chain bent about this groom-space axis by its length in radians (live)
    std::string rig_clip;          // File: the clip to play, empty = the first (live; ADR-1931)
    // ADR-2312: an `asset` layer's baked guide cache (an animated Alembic groom) plays on the
    // animation clock at `cache_speed`, pinned by `cache_pin` (1 follows it exactly, lower lets the
    // simulation add motion on top). It takes the place of the rig on layers that have one. Live.
    bool play_cache{true};
    float cache_speed{1.0f};
    float cache_pin{1.0f};
    float roughness{0.35f};
    float shift{0.05f};          // cuticle tilt (radians-ish) of the hair highlights
    float scatter{0.6f};         // light let through the strands
    friend bool operator==(const GroomComponent&, const GroomComponent&) = default;
};

// True when `a` and `b` grow and settle the same groom: they differ at most in fields the runtime
// reads every frame (wind, eddies, volume, LOD, shading, animation pins, sway and bend), so
// scripts and sliders can drive those without regrowing the hair (ADR-1918).
[[nodiscard]] bool same_build(const GroomComponent& a, const GroomComponent& b) noexcept;

// A groom component's hair rig on one layer (ADR-1918), with its pose and pin buffers.
struct ComponentRig {
    HairRig rig;
    std::vector<float> weights;           // per point, from animation_root / animation_tip
    float weights_root{-1}, weights_tip{-1};
    std::vector<math::Vec3> pose;         // posed guides, groom space
    std::vector<math::Vec3> axis;         // Auto, per joint: the sway axis of its chain (groom space)
    std::vector<float> phase;             // Auto, per joint: its chain's sway phase
    std::vector<float> share;             // Auto, per joint: its part of the chain's bend (0 at the root joint)
    std::vector<math::Quat> local;        // scratch
    bool skeleton{false};
    bool file{false}; // ADR-1931: the layer's stored rig, posed by its clips
};

// Whether the component rigs `layer`: rig not None and the layer simulated (Skeleton: scalp only).
[[nodiscard]] bool rigs_layer(const GroomComponent& c, const Layer& layer) noexcept;

// Builds the rig for `layer`: Auto runs auto_rig with rig_chains x rig_joints; Skeleton binds
// `bones` (the matched skin joints in their bind pose, groom space, parents first) to the guides.
[[nodiscard]] Result<ComponentRig> build_component_rig(const GroomComponent& c, const Layer& layer,
                                                       std::span<const HairJoint> bones = {});

// Poses `r` at `time` seconds and hands it to `sim` (set_animation). Auto: each chain swings by
// rig_sway at rig_sway_rate (chains out of phase) and bends by rig_bend, both spread along the
// chain; when both are zero the animation is cleared. Skeleton: `bones` are the joints' poses this
// frame in groom space. Returns whether an animation is set.
bool animate_component_rig(ComponentRig& r, const GroomComponent& c, const Layer& layer, float time, GuideSim& sim,
                           std::span<const JointPose> bones = {});

// ADR-2312: poses the guides of `layer` by its cache at `time` x cache_speed into `pose` and hands
// them to `sim` pinned by cache_pin. Returns whether an animation is set (false, and the
// animation cleared, when the layer has no cache, play_cache is off or the sizes differ).
bool animate_guide_cache(const GroomComponent& c, const Layer& layer, float time, std::vector<math::Vec3>& pose, GuideSim& sim);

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

// ADR-1929: the authored `groom` (a .vgroom) bound to `surface`: each layer's guides become
// curves re-rooted on their nearest triangle (layer_from_curves), so a groom made on one head
// mesh plays on another of similar shape; ties, leaders, regions and styles carry over, with the
// component's density_scale, width_scale and colours applied. Layers that cannot bind (no guide
// usable) are skipped with a warning; an error when none binds.
[[nodiscard]] Result<Groom> bind_authored_groom(const GroomComponent& c, const Groom& authored, const Surface& surface);
// ADR-2306: the same after fitting `authored` from `source` (the head it was authored on) onto
// `surface` with fit_groom (ADR-2305). Heads of different topology have no landmarks here, so
// they bind by the roots alone, with a warning; `report` receives the fit.
[[nodiscard]] Result<Groom> bind_authored_groom(const GroomComponent& c, const Groom& authored, const Surface& surface,
                                                const Surface& source, FitReport* report = nullptr,
                                                const LandmarkPairs* landmarks = nullptr);
// The same on make_head_surface(head_radius), for surface Head.
[[nodiscard]] Result<Groom> bind_authored_groom(const GroomComponent& c, const Groom& authored);
// A .vgroom document's text parsed into a Groom (from_json), with the JSON limits raised for
// large grooms.
[[nodiscard]] Result<Groom> parse_groom(std::string_view text);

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
