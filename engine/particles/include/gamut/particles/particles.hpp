// SPDX-License-Identifier: Apache-2.0
// CPU particle emitters for sparks, fire, smoke, dust and pickups.
//
// The module is headless and deterministic: every emitter owns a PCG32 stream seeded from its
// `seed` (or its entity UUID), and emitters are simulated independently, so a run produces
// bit-identical particles whether emitters are updated serially or on the job system.
// Each update also produces camera-independent billboards (world position, size, colour,
// rotation) that the runtime hands to the renderer (3D: depth-aware soft particles; 2D: sprites).
// Textures can be flipbooks (a grid of frames played over each particle's life or at a fixed
// rate), and particles can stretch along their velocity (sparks, rain, streaks).
#pragma once
#include "gamut/core/hash.hpp"
#include "gamut/core/math.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/graph/particle_graph.hpp"
#include "gamut/scene/reflect.hpp"
#include "gamut/scene/scene.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace gamut::jobs {
class JobSystem;
}

namespace gamut::particles {

// Hemisphere, Ring and Line (ADR-0346): Hemisphere emits from the upper half of the sphere
// outward; Ring emits from the circle of `radius` in the XZ plane within `angle` of +Y (or
// outward when `ring_outward`); Line emits from a segment along X of length box.x within `angle`
// of +Y.
enum class Shape : std::uint8_t { Point, Sphere, Cone, Box, Hemisphere, Ring, Line };
enum class Blend : std::uint8_t { Alpha, Additive };
// Textures that ship with the engine (ADR-0987), used when `texture` is empty. Smoke and Flame are
// 4 x 4 flipbooks: their grid replaces flipbook_columns/rows (flipbook_frames, fps, random start
// and blending still apply). Smoke plays once over a particle's life; Flame loops (set flipbook_fps).
enum class BuiltinTexture : std::uint8_t { SoftDisc, Smoke, Flame };
// Event (ADR-2520): the emitter's update graph fires it through the Update node's event input.
enum class SubEmitterTrigger : std::uint8_t { Death, Birth, Collision, Event };

// CPU particle collision (ADR-0306): one surface hit along a particle's step, in world space.
struct ParticleHit {
    math::Vec3 point;
    math::Vec3 normal; // unit, facing the incoming particle
};
// Nearest surface on the world-space segment from -> to, if any. Called from the particle
// system's worker jobs when ParticleSettings::jobs is set, so it must be safe to call from
// several threads at once and must not change the scene.
using ParticleCollider = std::function<bool(const math::Vec3& from, const math::Vec3& to, ParticleHit& hit)>;
// What an emitter does while no viewer can see its bounds (ADR-0210).
enum class Offscreen : std::uint8_t { Simulate, Throttle, Pause };
// Simulation level an emitter ran at in the last update (ADR-0210).
enum class Lod : std::uint8_t { Full, Throttled, Paused, Culled };

// Emits along the entity's local +Y axis (Sphere emits outward in all directions).
struct ParticleEmitterComponent {
    bool emitting{true};
    bool visible{true}; // false: still simulates but is not drawn and its particle lights are off (ADR-1554)
    bool loop{true};           // with duration > 0: restart the cycle (and its burst) when it ends
    bool world_space{true};    // false: particles follow the entity
    float duration{0};         // cycle length in seconds; 0 = emit forever
    float rate{20};            // particles per second while emitting
    std::uint32_t burst{0};    // particles emitted at the start of every cycle
    std::uint32_t max_particles{256};
    float lifetime_min{0.8f}, lifetime_max{1.2f};
    Shape shape{Shape::Cone};
    float radius{0.1f};        // sphere radius / cone base radius
    float angle{20};           // cone spread half-angle in degrees (Point, Cone, Box)
    math::Vec3 box{1, 1, 1};   // Box: full size
    bool ring_outward{false};  // Ring: particles leave radially (shockwaves) instead of along +Y
    // Emission extras (ADR-0346), as in Unity's Main and Emission modules:
    float start_delay{0};         // seconds after play before the first cycle starts
    bool prewarm{false};          // looping emitters start fully developed (one cycle, or the longest life)
    float rate_over_distance{0};  // extra particles per metre the emitter travels (dust behind a runner, tyre smoke)
    float inherit_velocity{0};    // fraction of the emitter's own velocity given to each new particle
    // Per-particle tint (ADR-0346): each particle's colour is multiplied by a random mix of
    // tint_min and tint_max chosen at birth (confetti, varied sparks, autumn leaves). Equal = no variation.
    math::Color tint_min{1, 1, 1, 1};
    math::Color tint_max{1, 1, 1, 1};
    // Force fields (ADR-0346): ParticleForceField entities in the scene push these particles.
    bool force_fields{true};
    // Particle lights (ADR-0347, Unity's Lights module): `lights` (0..1) of the particles carry a
    // real-time point light (no shadows) that moves with them and fades with their alpha; at most
    // light_max (<= kMaxEmitterLights) per emitter, oldest particles first. CPU emitters only.
    float lights{0};
    std::uint32_t light_max{4};
    float light_range{2};          // metres
    float light_intensity{2};
    bool light_particle_color{true}; // colour = the particle's colour; off = light_color
    math::Color light_color{1, 0.6f, 0.3f, 1};
    bool light_size_range{false};  // range scales with the particle's size relative to size_start
    float speed_min{1}, speed_max{2};
    math::Vec3 gravity{0, 0, 0}; // acceleration in m/s^2
    float drag{0};             // velocity damping per second
    float size_start{0.2f}, size_end{0.05f};
    float size_variation{0};   // 0..1 random per-particle size scale reduction
    math::Color color_start{1, 1, 1, 1};
    math::Color color_end{1, 1, 1, 0};
    float intensity{1};        // HDR multiplier on colour; > 1 glows through bloom
    // Over-life curves (ADR-0209). Time is the particle's age / lifetime (0..1); keys ascending,
    // at most kMaxCurveKeys used. A non-empty colour gradient replaces color_start -> color_end
    // (fire: white -> yellow -> orange -> dark red -> transparent); a non-empty size curve makes
    // the size size_start x curve(t) instead of size_start -> size_end (smoke puffs that grow fast
    // then slowly, sparks that pop then shrink). Empty = the linear start/end behaviour.
    std::vector<scene::GradientKey> color_over_life;
    std::vector<math::Vec2> size_over_life;
    // Motion multipliers over life (ADR-0211), same key rules; empty = 1. speed_over_life scales
    // how far the particle moves along its velocity each step (forces still act on the velocity),
    // so sparks can burst out then crawl and embers can slow before rising again; spin_over_life
    // scales the spin (debris that tumbles fast then settles).
    std::vector<math::Vec2> speed_over_life;
    std::vector<math::Vec2> spin_over_life;
    float spin_min{0}, spin_max{0}; // degrees per second
    Blend blend{Blend::Alpha};
    Uuid texture;              // optional texture asset; nil = builtin_texture
    BuiltinTexture builtin_texture{BuiltinTexture::SoftDisc};
    float softness{0.25f};     // metres over which particles fade into geometry
    // Lit (ADR-0214): smoke and dust take the sun (with its cascaded shadows) and the sky and
    // ground ambient; off = unlit colour (fire, sparks, energy). Local lights are not applied.
    bool lit{false};
    std::int32_t layer{0};     // 2D sprite layer
    std::uint32_t seed{0};     // 0 = derived from the entity UUID
    // Flipbook: the texture is a grid of frames, left to right then top to bottom.
    std::uint32_t flipbook_columns{1}, flipbook_rows{1}; // 1 x 1 = whole texture; at most 15 x 15
    std::uint32_t flipbook_frames{0}; // frames used (0 = columns x rows)
    float flipbook_fps{0};            // 0: frames span each particle's life once; > 0: loop at this rate
    bool flipbook_random_start{false}; // each particle starts on a random frame
    // Cross-fade each frame into the next (ADR-0493) so slow smoke and fire flipbooks play
    // smoothly instead of stepping; costs a second texture fetch per pixel. 3D billboards only.
    bool flipbook_blend{false};
    // Velocity stretch: a moving particle's length becomes size + speed x velocity_stretch
    // (seconds), aligned with its on-screen motion. 0 = square billboards that keep their spin.
    float velocity_stretch{0};
    // Trails: each particle leaves a camera-facing ribbon along its path. A new trail point is
    // recorded once the particle has moved `trail_min_distance` from the last one; points older
    // than `trail_lifetime` seconds expire, and the trail dies with its particle.
    float trail_lifetime{0};          // seconds; 0 = no trails
    float trail_min_distance{0.05f};  // metres between recorded points
    std::uint32_t trail_max_points{16}; // recorded points per particle (2..64; oldest dropped when full)
    float trail_width{1};             // trail width at the head, x particle size
    float trail_width_end{0};         // width at the tail as a fraction of the head width
    float trail_alpha_end{0};         // alpha at the tail as a fraction of the particle's alpha
    bool trail_billboards{true};      // also draw the particles themselves
    // Mesh particles (ADR-0215): each particle draws a lit, shadowed mesh instead of a billboard
    // (debris, shards, leaves, casings). The mesh is a built-in primitive or a model asset's mesh;
    // its size is the particle size (scale), it tumbles about a random per-particle axis by the
    // particle rotation and spin, or points its +Y along the motion when velocity_stretch > 0.
    // The material asset (or the model's own material, or a default one tinted by color_start)
    // is shared by every particle: colour/alpha over life does not apply to mesh particles.
    // CPU simulation only: a mesh emitter ignores `gpu`.
    std::string mesh_primitive;       // cube|sphere|plane|cylinder; empty and mesh_asset nil = billboards
    Uuid mesh_asset;                  // model asset; overrides mesh_primitive
    std::uint32_t mesh_index{0};      // mesh within the model
    Uuid mesh_material;               // optional material asset
    bool mesh_cast_shadows{true};
    // Turbulence (both paths): a divergence-free curl-noise acceleration field (Bridson et al. 2007)
    // that swirls particles without bunching them. Units: m/s^2 at peak; frequency in cycles per
    // metre; speed = how fast the field evolves (radians per second of field phase).
    float turbulence{0};
    float turbulence_frequency{0.5f};
    float turbulence_speed{1};
    // GPU simulation (ADR-0097, 3D views only): the CPU keeps the emission schedule and the exact
    // slot/lifetime bookkeeping, the renderer integrates and draws every particle in compute
    // shaders. Up to kMaxGpuParticles per emitter; per-particle CPU readback is not available.
    // Alpha-blended GPU emitters are depth sorted on the GPU every frame (ADR-0107). Trails are
    // recorded and built on the GPU (ADR-0110), up to 2^18 segments per emitter.
    bool gpu{false};
    // Particle update graph (ADR-2511, CPU emitters): a project-relative .vpfx path run once per
    // live particle every step, after gravity, drag, turbulence and force fields and before the
    // particle moves. Its Update node may add an acceleration, replace the velocity, multiply the
    // size and colour and kill the particle. A Spawn node in the same graph (ADR-2514) runs once
    // per newborn, after the emitter's shape, speed, lifetime and tint, and may set its starting
    // position, velocity, life, size and colour. Loaded through ParticleSettings::update_graphs;
    // empty = none. GPU emitters ignore it.
    std::string update_graph;
    // Depth-buffer collision (GPU emitters in world space): particles bounce off what the camera
    // sees, using the scene depth of the frame. Off-screen or hidden particles do not collide.
    // CPU emitters collide with the system's ParticleCollider instead (ADR-0306).
    bool collision{false};
    float bounce{0.4f};               // 0 = stop, 1 = perfectly elastic (normal component)
    float friction{0.2f};             // fraction of tangential speed removed per contact
    float collision_thickness{0.5f};  // metres behind the visible surface still treated as solid
    // CPU emitters (ADR-0306): with `collision` on, each particle's step is tested against the
    // system's ParticleCollider (the player uses physics raycasts) and reflected with bounce and
    // friction. collision_kill removes the particle on its first contact (rain, sparks);
    // collision_life_loss removes that fraction of the particle's lifetime per contact. Particles
    // are points (size is ignored) and each step reacts to at most one surface.
    bool collision_kill{false};
    float collision_life_loss{0};
    // Sub-emitter (ADR-0108, CPU source emitters): when one of this emitter's particles dies (or
    // is born, or hits a surface: SubEmitterTrigger::Collision, ADR-0306, or its update graph's
    // event turns true: SubEmitterTrigger::Event, ADR-2520), the `sub_emitter` entity's emitter spawns `sub_emitter_count` particles from its
    // own shape, placed at that particle's position and oriented like the target entity, adding
    // `sub_emitter_inherit_velocity` x the particle's velocity. Delivered on the target's next
    // update (one step later), in a fixed order, so runs stay deterministic. The target may be a
    // CPU or GPU emitter, and may have its own sub-emitter; an emitter cannot target itself.
    Uuid sub_emitter;
    SubEmitterTrigger sub_emitter_trigger{SubEmitterTrigger::Death};
    std::uint32_t sub_emitter_count{8};
    float sub_emitter_inherit_velocity{0};
    // Simulation LOD (ADR-0210), measured from the nearest viewer (ParticleSystem::set_viewers, or
    // every primary camera in the scene). No viewers: every emitter runs at full rate.
    //   cull_distance: farther than this, the emitter's particles are removed and it stops
    //     emitting until a viewer comes back within range (its cycle and bursts restart).
    //   lod_distance: farther than this, the emitter updates only lod_rate times per second (with
    //     the elapsed time, so motion and lifetimes stay correct) and spawns lod_spawn_scale of its
    //     rate and bursts.
    //   offscreen: no viewer's frustum touches its bounds: keep simulating, throttle like a
    //     distant emitter, or pause (frozen, no spawning) until seen again.
    float cull_distance{0};   // metres; 0 = never
    float lod_distance{0};    // metres; 0 = never throttle by distance
    float lod_rate{15};       // updates per second while throttled
    float lod_spawn_scale{0.5f}; // 0..1 fraction of rate and bursts while throttled
    Offscreen offscreen{Offscreen::Simulate};
};

// A force field that pushes the particles of every emitter with `force_fields` on (ADR-0346),
// like Unity's Particle System Force Field and Godot's GPUParticlesAttractor3D. The field sits at
// its entity and uses the entity's +Y axis as the vortex axis and the wind direction.
enum class ForceFieldKind : std::uint8_t {
    Attract, // pulls towards the centre (negative strength pushes away: explosions, repellers)
    Vortex,  // swirls around the +Y axis (negative strength turns the other way); `pull` draws inward
    Wind,    // pushes along +Y (gusts, updrafts, fans)
};
// Where a field acts (ADR-1287): a sphere of `radius`, or a box of `size` oriented and scaled
// by the entity (fans, updraft columns, wind tunnels, corridors).
enum class ForceFieldShape : std::uint8_t { Sphere, Box };
struct ParticleForceFieldComponent {
    bool enabled{true};
    ForceFieldKind kind{ForceFieldKind::Attract};
    float strength{5};   // acceleration in m/s^2 at the centre
    float radius{5};     // Sphere: metres of influence; 0 = everywhere
    bool falloff{true};  // fade linearly to nothing at the radius (Box: at the faces)
    float pull{0};       // Vortex: extra acceleration towards the axis (m/s^2)
    ForceFieldShape shape{ForceFieldShape::Sphere};
    math::Vec3 size{4, 4, 4}; // Box: edge lengths in entity space (the entity's scale applies)
};
// A field resolved to world space for one update.
struct ForceField {
    math::Vec3 position;
    math::Vec3 axis{0, 1, 0}; // unit
    ForceFieldKind kind{ForceFieldKind::Attract};
    float strength{0};
    float radius{0};
    bool falloff{true};
    float pull{0};
    ForceFieldShape shape{ForceFieldShape::Sphere};
    math::Vec3 right{1, 0, 0};    // Box: unit entity +X (the box's third axis is cross(right, axis))
    math::Vec3 half_extents{};    // Box: world half sizes along right, axis and their cross
};
// Fields one update applies (the nearest to the scene origin are not preferred: scene order).
constexpr std::size_t kMaxForceFields = 8;
// Acceleration the fields give a particle at world position `p`. Mirrored by particle_sim.comp.
[[nodiscard]] math::Vec3 force_field_acceleration(std::span<const ForceField> fields, const math::Vec3& p);
// The scene's enabled force fields in world space, at most kMaxForceFields, in scene order.
[[nodiscard]] std::vector<ForceField> gather_force_fields(scene::Scene& scene);

// A point of view for particle LOD: its position, and optionally the frustum it renders.
struct ParticleViewer {
    math::Vec3 position;
    math::Frustum frustum{};
    bool has_frustum{false}; // false: sees every emitter (distance rules still apply)
};

constexpr std::uint32_t kMaxCpuParticles = 65536;
constexpr std::uint32_t kMaxGpuParticles = 1u << 20;
// Keys of color_over_life / size_over_life that are evaluated (both paths).
constexpr std::size_t kMaxCurveKeys = 8;
// Sub-emitter events one emitter can queue per update (further events are dropped).
constexpr std::uint32_t kMaxSubEmitterEvents = 4096;

// Curl-noise acceleration of `e` at `position` (simulation space) and emitter time `time`
// (seconds). Exactly divergence-free. Mirrored by engine/render/shaders/particle_sim.comp.
[[nodiscard]] math::Vec3 turbulence_at(const ParticleEmitterComponent& e, const math::Vec3& position, float time);
// Phase used by the field for emitter time `time` (wrapped so float precision holds for days).
[[nodiscard]] float turbulence_phase(const ParticleEmitterComponent& e, double time);

// Colour (before intensity, alpha unclamped) and size factor (before the per-particle scale) at
// normalised age t. Mirrored by particle_sim.comp.
[[nodiscard]] math::Color color_at(const ParticleEmitterComponent& e, float t);
[[nodiscard]] float size_at(const ParticleEmitterComponent& e, float t);
// Largest size_at over the particle's life (bounds).
[[nodiscard]] float max_size(const ParticleEmitterComponent& e);
// Mesh particles (ADR-0215): the emitter draws meshes, and is then always CPU-simulated.
[[nodiscard]] bool has_mesh(const ParticleEmitterComponent& e);
[[nodiscard]] bool simulated_on_gpu(const ParticleEmitterComponent& e);
// Speed and spin multipliers at normalised age t (1 when the curve is empty; ADR-0211).
[[nodiscard]] float speed_at(const ParticleEmitterComponent& e, float t);
[[nodiscard]] float spin_at(const ParticleEmitterComponent& e, float t);
// Largest |speed_at| over the particle's life (bounds).
[[nodiscard]] float max_speed_scale(const ParticleEmitterComponent& e);
// Frame shown at `age` of `life` seconds, given the particle's start frame (exposed for tests).
[[nodiscard]] std::uint32_t flipbook_frame(const ParticleEmitterComponent& e, float age, float life, std::uint32_t start);
// Flipbook frame with its blend into the next one (ADR-0493): the integer part as flipbook_frame,
// the fraction how far the particle is toward the next frame (0 on the last frame of a
// once-over-life flipbook, which does not wrap).
[[nodiscard]] float flipbook_frame_blended(const ParticleEmitterComponent& e, float age, float life, std::uint32_t start);
// Billboard grid value for an emitter (0 when the flipbook is off; negative when blended).
[[nodiscard]] float flipbook_grid(const ParticleEmitterComponent& e);
// Usable frame count (columns x rows, clamped by flipbook_frames); 1 when the flipbook is off.
[[nodiscard]] std::uint32_t flipbook_frame_count(const ParticleEmitterComponent& e);
// Flipbook grid actually drawn: the built-in flipbook's 4 x 4 when one is in use (no texture
// asset, builtin_texture Smoke or Flame), otherwise flipbook_columns/rows clamped to 1..15.
[[nodiscard]] std::uint32_t flipbook_columns_used(const ParticleEmitterComponent& e);
[[nodiscard]] std::uint32_t flipbook_rows_used(const ParticleEmitterComponent& e);

// One particle ready for drawing. Layout matches render::ParticleInstance (48 bytes).
struct Billboard {
    math::Vec3 position;
    float size{0};
    math::Color color;
    float rotation{0}; // radians (screen plane; stretched particles point along their velocity)
    float frame{0};    // flipbook frame (with blending, the fraction is the mix into the next frame)
    float grid{0};     // flipbook grid = columns * 16 + rows (0 = whole texture); blended (ADR-0493):
                       // -(frames * 256 + columns * 16 + rows)
    float aspect{0};   // height / width along the rotated up axis (0 = square)
};
static_assert(sizeof(Billboard) == 48);

// One trail point, tail to head within its strip. Layout matches render::RibbonPoint (48 bytes).
struct RibbonPoint {
    math::Vec3 position; // world space
    float width{0};      // full width in metres
    math::Color color;
    float v{0};          // 0 at the head, 1 at the end of the trail lifetime
    float reserved[3]{};
};
static_assert(sizeof(RibbonPoint) == 48);

// GPU particle state, one per slot (64 bytes, std430). Layout matches the `Particle` struct in
// particle_sim.comp and render::GpuParticleSpawn (slot in meta.x for spawns).
struct GpuParticle {
    math::Vec3 position; // simulation space (world, or emitter-local without world_space)
    float age{0};        // seconds; dead when age >= life
    math::Vec3 velocity;
    float life{0};
    float rotation{0}, spin{0}, size_scale{1}, start_frame{0};
    std::uint32_t meta[4]{}; // x: slot (spawn records) / birth serial (GPU state)
};
static_assert(sizeof(GpuParticle) == 64);

// A particle the CPU spawned for the GPU: initial state at `time` (emitter clock), in slot
// `particle.meta[0]`. Layout matches render::GpuParticleSpawnRecord (80 bytes).
struct GpuSpawnRecord {
    GpuParticle particle;
    std::uint64_t index{0}; // spawn sequence number (0, 1, 2, ...)
    double time{0};         // emitter clock at birth
};
static_assert(sizeof(GpuSpawnRecord) == 80);

// What a renderer needs to keep its GPU copy of an emitter in step with the CPU schedule.
struct GpuEmitterView {
    std::uint64_t key{0};        // stable per entity (from its UUID)
    std::uint64_t instance{0};   // changes when the emitter state is recreated (scene reload, play)
    std::uint32_t generation{0}; // bumped by reset() or a capacity change: drop every particle
    std::uint32_t capacity{0};   // slots
    std::uint32_t alive{0};      // exact live count (CPU bookkeeping)
    double time{0};              // emitter clock after the last update
    std::uint64_t spawned{0};    // spawn records issued so far (next index)
    std::span<const GpuSpawnRecord> records; // recent spawns, ascending index (oldest may be trimmed)
    math::Mat4 world{math::Mat4::identity()}; // emitter transform (local-space emitters)
    std::span<const ForceField> fields;       // ADR-0346: force fields acting on it (valid until the next update)
};

// A light carried by a particle (ADR-0347), world space.
inline constexpr std::uint32_t kMaxEmitterLights = 32;
struct ParticleLight {
    math::Vec3 position;
    math::Color color{1, 1, 1, 1};
    float intensity{0};
    float range{0};
};

struct EmitterView {
    scene::Entity entity;
    const ParticleEmitterComponent* emitter{nullptr};
    std::span<const Billboard> billboards;
    std::span<const math::Vec3> velocities; // world space, parallel to billboards; empty unless stretched
    math::Aabb bounds; // world space (billboards and trails); invalid when empty
    std::span<const RibbonPoint> ribbon_points; // every trail, tail to head
    std::span<const std::uint32_t> ribbon_strips; // point count of each trail (>= 2)
    const GpuEmitterView* gpu{nullptr}; // GPU emitters: simulated by the renderer (billboards empty)
    // Mesh emitters (ADR-0215): one world matrix per particle (billboards empty).
    std::span<const math::Mat4> mesh_transforms;
    std::span<const ParticleLight> lights; // ADR-0347 (CPU emitters with `lights` > 0)
};

struct EmitterStatus {
    bool valid{false};
    std::uint32_t alive{0};
    std::uint64_t emitted{0}; // total since start
    float time{0};            // seconds into the current cycle
    bool finished{false};     // non-looping cycle ended and every particle died
    Lod lod{Lod::Full};       // simulation level in the last update (ADR-0210)
    float viewer_distance{-1}; // metres to the nearest viewer in the last update; -1 = no viewers
    bool budget_limited{false}; // the simulation budget cut its spawning in the last update (ADR-0213)
};

struct ParticleStats {
    std::uint32_t emitters{0}, alive{0}, spawned{0}, died{0};
    std::uint32_t gpu_emitters{0}, gpu_alive{0}; // subset simulated on the GPU
    std::uint32_t sub_emitter_events{0};  // source particle births/deaths delivered to a target this update
    std::uint32_t sub_emitter_dropped{0}; // events with no valid target (missing, self, not an emitter) or over the target's queue
    // Simulation LOD (ADR-0210): emitters per level this update, and throttled emitters that
    // skipped this update (waiting for their next lod_rate step).
    std::uint32_t lod_full{0}, lod_throttled{0}, lod_paused{0}, lod_culled{0}, lod_skipped{0};
    std::uint32_t viewers{0};
    // ADR-0213: emitters whose spawning the budget cut, and particles not spawned because of it.
    std::uint32_t budget_limited{0}, budget_denied{0};
    // ADR-0306: CPU collider queries made and surface contacts this update.
    std::uint32_t collision_queries{0}, collisions{0};
    // ADR-0346: force fields applied this update (at most kMaxForceFields).
    std::uint32_t force_fields{0};
    // ADR-2511: particles run through an update graph, and emitters whose graph did not load.
    std::uint32_t graph_particles{0}, graph_failed{0};
    // ADR-2514: newborn particles run through a graph's Spawn stage.
    std::uint32_t graph_spawned{0};
};

// Project-relative .vpfx path -> compiled particle update graph (ADR-2511).
using ParticleGraphLoader = std::function<Result<std::shared_ptr<const graph::ParticleProgram>>(std::string_view path)>;

struct ParticleSettings {
    jobs::JobSystem* jobs{nullptr};    // simulates emitters in parallel when set
    std::uint32_t parallel_threshold{4}; // minimum emitters before using jobs
    // Width / height assumed for automatic camera viewers (the simulation does not know the
    // window): wide by default so off-screen tests stay conservative on any screen.
    float viewer_aspect{2.4f};
    // Simulation budget (ADR-0213): live particles across every CPU emitter, 0 = unlimited.
    // Each update hands out room nearest emitter first (distance to the nearest viewer, then
    // scene order), so distant emitters stop spawning when the budget is full and their existing
    // particles live out. GPU emitters are bounded by their max_particles and the renderer.
    std::uint32_t max_cpu_particles{0};
    // CPU particle collision (ADR-0306); empty = CPU emitters do not collide.
    ParticleCollider collider;
    // Particle update graphs (ADR-2511): project-relative .vpfx path -> compiled program (or an
    // error). Called from update() on the calling thread, once per path until reload_graphs();
    // empty = emitters' update_graph is ignored.
    ParticleGraphLoader update_graphs;
};

// Reads `<assets_root>/<path>` and compiles it (paths leaving the folder are refused).
[[nodiscard]] ParticleGraphLoader particle_graph_directory_loader(std::filesystem::path assets_root);

class ParticleSystem {
public:
    explicit ParticleSystem(ParticleSettings settings = {});
    ~ParticleSystem();
    ParticleSystem(const ParticleSystem&) = delete;
    ParticleSystem& operator=(const ParticleSystem&) = delete;
    // Simulates every emitter by `dt`. Calls sync() first, so it may add or remove runtime
    // state; after sync() in the same frame it makes no structural change to the world.
    void update(scene::Scene& scene, float dt);
    // Adds runtime state to new emitters and drops it from removed or filtered-out ones: the
    // only structural changes the particle simulation makes. Run on its own before a parallel
    // update (ADR-0502) so the update itself can share a batch with other systems. Returns
    // the number of emitters whose state was added or removed.
    std::size_t sync(scene::Scene& scene);
    [[nodiscard]] const ParticleStats& stats() const noexcept { return stats_; }
    // Replaces ParticleSettings::collider (e.g. once the physics world exists).
    void set_collider(ParticleCollider collider) { settings_.collider = std::move(collider); }
    // Viewers for simulation LOD (ADR-0210); replaces the automatic scene-camera viewers until
    // use_scene_cameras(). An empty span means "no viewers": every emitter at full rate.
    void set_viewers(std::span<const ParticleViewer> viewers);
    void use_scene_cameras();
    [[nodiscard]] std::span<const ParticleViewer> viewers() const noexcept { return viewers_; }
    // Force fields used by the last update (ADR-0346), in world space.
    [[nodiscard]] std::span<const ForceField> force_fields() const noexcept { return fields_; }
    // Restricts the simulation to emitters the filter accepts (ADR-0484: Studio previews only
    // the selected effect in edit mode). Rejected emitters lose their particles and runtime
    // state, so they draw nothing; an empty filter (the default) simulates every emitter.
    void set_filter(std::function<bool(scene::Entity)> filter) { filter_ = std::move(filter); }
    // Forgets loaded update graphs (after .vpfx files changed); they load again on the next update.
    void reload_graphs() { graphs_.clear(); }
    // Replaces ParticleSettings::update_graphs and forgets loaded graphs.
    void set_update_graphs(ParticleGraphLoader loader) {
        settings_.update_graphs = std::move(loader);
        graphs_.clear();
    }
    // The load error of an update graph path used by the last update, empty when it loaded (ADR-2511).
    [[nodiscard]] std::string graph_error(std::string_view path) const;

private:
    ParticleSettings settings_;
    ParticleStats stats_;
    std::vector<ParticleViewer> viewers_;
    bool explicit_viewers_{false};
    std::vector<ForceField> fields_;
    std::function<bool(scene::Entity)> filter_;
    struct LoadedGraph {
        std::shared_ptr<const graph::ParticleProgram> program;
        std::string error;
    };
    std::unordered_map<std::string, LoadedGraph> graphs_;
    struct Work;
    std::vector<Work> work_;
};

void register_components();
// Primary cameras of `scene` as viewers (perspective or orthographic frustum at `aspect`).
[[nodiscard]] std::vector<ParticleViewer> camera_viewers(scene::Scene& scene, float aspect);
// Installs "particles.sync" and "particles.update" (Phase::PostUpdate, after scripts and physics
// moved the emitters). The sync system makes the structural changes and runs alone; the update
// is parallel (ADR-0502): it reads Transform, emitter, force-field, camera components and physics
// queries, writes only particle state ("EmitterState", "particles"), and may run on a worker at
// the same time as other parallel PostUpdate systems such as "audio.update".
[[nodiscard]] gameplay::SystemOptions particle_update_options();
void add_particle_systems(gameplay::Simulation& sim, ParticleSystem& system);

// Removes the runtime state (live particles, cycle time) of every emitter in `scene`.
void clear_simulation(scene::Scene& scene);
// Queues `count` extra particles on the next update (emitter need not be emitting).
bool emit(scene::Scene& scene, scene::Entity e, std::uint32_t count);
// Kills every live particle and restarts the cycle.
bool reset(scene::Scene& scene, scene::Entity e);
[[nodiscard]] EmitterStatus status(scene::Scene& scene, scene::Entity e);
// Re-aims a stretched billboard (aspect > 1) along its velocity's on-screen direction for a camera
// with view matrix `view`, shortening the streak as the motion turns toward the view axis.
void aim_stretched(Billboard& b, const math::Vec3& velocity, const math::Mat4& view);
// Texture rectangle (u0, v0 top, u1, v1 bottom) of a billboard's flipbook frame; whole texture when off.
[[nodiscard]] math::Vec4 flipbook_uv(const Billboard& b);
// Reference integration of one GPU particle over `dt` seconds starting at emitter time `time`
// (exactly what particle_sim.comp does, minus depth collision); used by tests and tooling.
void gpu_integrate(const ParticleEmitterComponent& e, GpuParticle& p, float dt, double time);
// The same with force fields (ADR-0346): `world` is the emitter transform for local-space emitters.
void gpu_integrate(const ParticleEmitterComponent& e, GpuParticle& p, float dt, double time, std::span<const ForceField> fields,
                   const math::Mat4& world);
// Tint the GPU gives a particle in `slot` born on frame `serial` (ADR-0346; white when tint_min == tint_max).
[[nodiscard]] math::Color gpu_tint(const ParticleEmitterComponent& e, std::uint32_t slot, std::uint32_t serial);
// Billboard the GPU writes for a particle (world = emitter transform, view = camera view for
// stretched particles). Dead particles give size 0.
[[nodiscard]] Billboard gpu_billboard(const ParticleEmitterComponent& e, const GpuParticle& p, const math::Mat4& world,
                                      const math::Mat4& view);
// Every emitter with its billboards from the last update. Billboards are empty when
// trail_billboards is off; trails only appear in ribbon_points.
void gather(scene::Scene& scene, std::vector<EmitterView>& out);

} // namespace gamut::particles
