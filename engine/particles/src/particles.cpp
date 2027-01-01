// SPDX-License-Identifier: Apache-2.0
#include "gamut/particles/particles.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/jobs.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <limits>
#include <atomic>
#include <cmath>
#include <deque>
#include <format>
#include <functional>
#include <mutex>

namespace gamut::particles {

using math::Aabb;
using math::Color;
using math::Mat4;
using math::Vec3;
using scene::Entity;
using scene::Scene;

namespace {

constexpr std::uint32_t kHardCap = kMaxCpuParticles;
constexpr float kPi = 3.14159265358979f;
// Spawn records kept for renderers that join late or skip frames (live particles only).
constexpr std::size_t kMaxRetainedRecords = 65536;
std::atomic<std::uint64_t> g_instances{1};

struct Particle {
    Vec3 position;
    float age{0};
    Vec3 velocity;
    float life{1};
    float rotation{0};
    float spin{0};
    float size_scale{1};
    std::uint32_t start_frame{0};
    std::uint32_t trail_count{0}; // recorded trail points (in EmitterState::trail)
    Vec3 axis{0, 1, 0};           // mesh particles: tumble axis (unit)
    Color tint{1, 1, 1, 1};       // ADR-0346 per-particle tint
    std::uint32_t id{0};          // ADR-0347: birth order, picks which particles carry lights
    float graph_size{1};          // ADR-2511: update graph multipliers
    Color graph_color{1, 1, 1, 1};
    math::Vec4 graph_custom{};    // ADR-2520: the graph's custom numbers
    bool graph_event{false};      // ADR-2520: the Update event flag last step (fires on false -> true)
};

struct TrailPoint {
    Vec3 position; // simulation space (world or emitter-local)
    float age{0};  // particle age when recorded
};

// CPU bookkeeping of a GPU emitter: which slots are live until when, and recent spawns.
struct GpuBook {
    std::uint32_t capacity{0};
    std::uint32_t generation{0};
    std::uint64_t instance{0};
    double time{0};
    std::uint64_t spawned{0};
    std::vector<std::pair<double, std::uint32_t>> live; // min-heap on death time
    std::vector<std::uint32_t> free;                    // stack, lowest slot on top initially
    std::vector<GpuSpawnRecord> records;                // ascending index from `head`
    std::size_t head{0};
    std::deque<std::pair<double, Aabb>> boxes; // spawn-position boxes until their last particle dies
    Mat4 prev_world{Mat4::identity()};
    bool has_prev{false};
    GpuEmitterView view;
};

// A source particle's birth or death, in world space, waiting for the target emitter.
struct SubEvent {
    Vec3 position;
    Vec3 velocity; // already scaled by the source's sub_emitter_inherit_velocity
    std::uint32_t count{0};
};

// Runtime state, not serialized: rebuilt (empty) after loading.
struct EmitterState {
    std::vector<Particle> particles;
    std::vector<ParticleLight> lights; // ADR-0347
    std::uint32_t next_id{0};
    std::vector<Billboard> billboards;
    std::vector<Vec3> velocities;
    std::vector<Mat4> mesh_transforms; // mesh emitters (ADR-0215), replaces billboards
    std::vector<TrailPoint> trail; // trail_cap points per particle, parallel to particles
    std::uint32_t trail_cap{0};
    std::vector<RibbonPoint> ribbon_points;
    std::vector<std::uint32_t> ribbon_strips;
    Aabb bounds;
    Random rng{1, 1};
    bool seeded{false};
    bool started{false};
    bool finished{false};
    float time{0};
    float accumulator{0};
    std::uint32_t pending{0};
    std::uint64_t emitted{0};
    double clock{0}; // seconds since the emitter started (turbulence phase)
    bool gpu{false}; // simulated by the last update on the GPU path
    GpuBook book;
    std::vector<SubEvent> events;   // produced by the last update (this emitter as a source)
    std::shared_ptr<const graph::ParticleProgram> program; // ADR-2511 update graph, resolved by update()
    std::vector<math::Vec4> graph_registers;                // its scratch registers
    std::vector<SubEvent> incoming; // delivered by sources, spawned on the next update
    // Simulation LOD (ADR-0210).
    float spawn_scale{1};      // applied to rate and bursts by schedule()
    float lod_accumulator{0};  // seconds not yet simulated while throttled
    Lod lod{Lod::Full};
    float viewer_distance{-1};
    // Simulation budget (ADR-0213): new particles this emitter may add in the coming update.
    std::uint32_t budget_room{std::numeric_limits<std::uint32_t>::max()};
    std::uint32_t budget_denied{0}; // particles the budget held back in the last update
    // ADR-0346: start delay, emitter motion (inherited velocity, emission over distance), prewarm.
    float delay_elapsed{0};
    Vec3 prev_origin;
    bool has_origin{false};
    float distance_accumulator{0};
    Vec3 emitter_velocity;   // world space, measured over the last update
    float moved{0};          // metres the emitter travelled in this update
    bool prewarmed{false};
};

// Measures the emitter's motion since the last update (ADR-0346). Jumps of more than 100 m are
// teleports: they neither emit along the way nor give particles a huge velocity.
void track_origin(EmitterState& s, const Mat4& world, float dt) {
    const Vec3 origin = world.transform_point({0, 0, 0});
    s.moved = 0;
    s.emitter_velocity = {};
    if (s.has_origin) {
        const Vec3 d = origin - s.prev_origin;
        const float len = math::length(d);
        if (std::isfinite(len) && len <= 100.0f) {
            s.moved = len;
            if (dt > 1e-6f) s.emitter_velocity = d * (1.0f / dt);
        }
    }
    s.prev_origin = origin;
    s.has_origin = true;
}

Color tint_mix(const ParticleEmitterComponent& e, float t) {
    return Color(math::lerp(e.tint_min.r, e.tint_max.r, t), math::lerp(e.tint_min.g, e.tint_max.g, t),
                 math::lerp(e.tint_min.b, e.tint_max.b, t), math::lerp(e.tint_min.a, e.tint_max.a, t));
}
bool tint_varies(const ParticleEmitterComponent& e) {
    return e.tint_min.r != e.tint_max.r || e.tint_min.g != e.tint_max.g || e.tint_min.b != e.tint_max.b || e.tint_min.a != e.tint_max.a;
}

// ADR-0347: whether the particle born as number `id` carries a light (stable for its whole life).
bool light_carrier(std::uint32_t id, float ratio) {
    if (ratio >= 1.0f) return true;
    std::uint32_t h = id * 2654435761u ^ 0x9e3779b9u;
    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    return static_cast<float>(h >> 8) * (1.0f / 16777216.0f) < ratio;
}

float clamp01(float v) { return std::clamp(v, 0.0f, 1.0f); }

Vec3 cone_direction(Random& rng, float half_angle_degrees) {
    const float cos_max = std::cos(std::clamp(half_angle_degrees, 0.0f, 180.0f) * (kPi / 180.0f));
    const float c = 1.0f - rng.next_float() * (1.0f - cos_max);
    const float s = std::sqrt(std::max(0.0f, 1.0f - c * c));
    const float phi = rng.next_float() * 2.0f * kPi;
    return {s * std::cos(phi), c, s * std::sin(phi)};
}

Vec3 sphere_direction(Random& rng) {
    const float z = rng.next_float() * 2.0f - 1.0f;
    const float s = std::sqrt(std::max(0.0f, 1.0f - z * z));
    const float phi = rng.next_float() * 2.0f * kPi;
    return {s * std::cos(phi), s * std::sin(phi), z};
}

// Spawn position and direction in emitter-local space.
void sample_shape(const ParticleEmitterComponent& e, Random& rng, Vec3& pos, Vec3& dir) {
    switch (e.shape) {
    case Shape::Point:
        pos = {};
        dir = cone_direction(rng, e.angle);
        break;
    case Shape::Sphere: {
        dir = sphere_direction(rng);
        pos = dir * (std::max(0.0f, e.radius) * std::cbrt(rng.next_float()));
        break;
    }
    case Shape::Cone: {
        const float r = std::max(0.0f, e.radius) * std::sqrt(rng.next_float());
        const float phi = rng.next_float() * 2.0f * kPi;
        pos = {r * std::cos(phi), 0.0f, r * std::sin(phi)};
        dir = cone_direction(rng, e.angle);
        break;
    }
    case Shape::Box:
        pos = {(rng.next_float() - 0.5f) * e.box.x, (rng.next_float() - 0.5f) * e.box.y, (rng.next_float() - 0.5f) * e.box.z};
        dir = cone_direction(rng, e.angle);
        break;
    case Shape::Hemisphere: { // ADR-0346: the upper half (+Y) of the sphere
        dir = sphere_direction(rng);
        dir.y = std::fabs(dir.y);
        pos = dir * (std::max(0.0f, e.radius) * std::cbrt(rng.next_float()));
        break;
    }
    case Shape::Ring: { // ADR-0346: the circle of `radius` in the XZ plane
        const float phi = rng.next_float() * 2.0f * kPi;
        const Vec3 out{std::cos(phi), 0.0f, std::sin(phi)};
        pos = out * std::max(0.0f, e.radius);
        dir = cone_direction(rng, e.angle);
        if (e.ring_outward) { // the cone around +Y turned onto the outward direction
            const Vec3 bx{0, 1, 0}, bz = math::cross(bx, out);
            dir = math::normalize(bx * dir.x + out * dir.y + bz * dir.z);
        }
        break;
    }
    case Shape::Line: // ADR-0346: a segment along X of length box.x
        pos = {(rng.next_float() - 0.5f) * e.box.x, 0.0f, 0.0f};
        dir = cone_direction(rng, e.angle);
        break;
    }
}

std::uint32_t grid_axis(std::uint32_t n) { return std::clamp<std::uint32_t>(n, 1, 15); }

bool has_sub_emitter(const ParticleEmitterComponent& e) { return !e.sub_emitter.is_nil() && e.sub_emitter_count > 0; }

void push_event(const ParticleEmitterComponent& e, EmitterState& s, const Vec3& position, const Vec3& velocity) {
    if (s.events.size() >= kMaxSubEmitterEvents) return;
    const float inherit = std::isfinite(e.sub_emitter_inherit_velocity) ? e.sub_emitter_inherit_velocity : 0.0f;
    s.events.push_back({position, velocity * inherit, std::min(e.sub_emitter_count, kMaxCpuParticles)});
}

// Placement of a sub-emitter spawn: the target's shape sample `pos`/`dir` (emitter-local) moved to
// the event position, oriented by the target transform. Results are in simulation space.
void place_sub(const ParticleEmitterComponent& e, const Mat4& world, const SubEvent& ev, const Vec3& pos, const Vec3& dir,
               float speed, Vec3& out_pos, Vec3& out_vel) {
    const Vec3 wp = ev.position + world.transform_vector(pos);
    const Vec3 wv = math::normalize(world.transform_vector(dir)) * speed + ev.velocity;
    if (e.world_space) {
        out_pos = wp;
        out_vel = wv;
    } else {
        const Mat4 inv = math::inverse(world);
        out_pos = inv.transform_point(wp);
        out_vel = inv.transform_vector(wv);
    }
}

} // namespace

namespace {
bool builtin_flipbook(const ParticleEmitterComponent& e) {
    return e.texture.is_nil() && (e.builtin_texture == BuiltinTexture::Smoke || e.builtin_texture == BuiltinTexture::Flame);
}
} // namespace

std::uint32_t flipbook_columns_used(const ParticleEmitterComponent& e) { return builtin_flipbook(e) ? 4u : grid_axis(e.flipbook_columns); }
std::uint32_t flipbook_rows_used(const ParticleEmitterComponent& e) { return builtin_flipbook(e) ? 4u : grid_axis(e.flipbook_rows); }

std::uint32_t flipbook_frame_count(const ParticleEmitterComponent& e) {
    const std::uint32_t all = flipbook_columns_used(e) * flipbook_rows_used(e);
    return e.flipbook_frames > 0 ? std::min(e.flipbook_frames, all) : all;
}

std::uint32_t flipbook_frame(const ParticleEmitterComponent& e, float age, float life, std::uint32_t start) {
    const std::uint32_t n = flipbook_frame_count(e);
    if (n <= 1) return 0;
    std::uint64_t f = 0;
    if (e.flipbook_fps > 0 && std::isfinite(e.flipbook_fps)) {
        f = static_cast<std::uint64_t>(std::max(0.0f, age) * e.flipbook_fps);
    } else {
        const float t = life > 0 ? std::clamp(age / life, 0.0f, 1.0f) : 0.0f;
        f = std::min<std::uint64_t>(n - 1, static_cast<std::uint64_t>(t * static_cast<float>(n)));
    }
    return static_cast<std::uint32_t>((f + start) % n);
}

float flipbook_frame_blended(const ParticleEmitterComponent& e, float age, float life, std::uint32_t start) {
    const std::uint32_t n = flipbook_frame_count(e);
    if (n <= 1) return 0.0f;
    double pos = 0.0;
    bool wraps = true;
    if (e.flipbook_fps > 0 && std::isfinite(e.flipbook_fps)) {
        pos = static_cast<double>(std::max(0.0f, age)) * static_cast<double>(e.flipbook_fps);
    } else {
        const float t = life > 0 ? std::clamp(age / life, 0.0f, 1.0f) : 0.0f;
        // Frame centres sit at (i + 0.5) / n of the life, so frame 0 shows alone at birth and
        // the last frame alone at death.
        pos = std::clamp(static_cast<double>(t) * n - 0.5, 0.0, static_cast<double>(n - 1));
        wraps = false;
    }
    const double whole = std::floor(pos);
    float frac = static_cast<float>(pos - whole);
    const auto f = static_cast<std::uint64_t>(whole);
    if (!wraps && f >= n - 1) frac = 0.0f;
    const auto frame = static_cast<std::uint32_t>((f + start) % n);
    return static_cast<float>(frame) + std::min(frac, 0.999f);
}

float flipbook_grid(const ParticleEmitterComponent& e) {
    const std::uint32_t cols = flipbook_columns_used(e), rows = flipbook_rows_used(e);
    if (cols * rows <= 1) return 0.0f;
    const float g = static_cast<float>(cols * 16 + rows);
    return e.flipbook_blend ? -(static_cast<float>(flipbook_frame_count(e) * 256) + g) : g;
}

void aim_stretched(Billboard& b, const Vec3& velocity, const Mat4& view) {
    if (b.aspect <= 1.0f) return;
    // Screen-space direction of motion: the derivative of the perspective projection of the
    // view-space position p moving with view-space velocity d is proportional to
    // (d.xy * -p.z + p.xy * d.z).
    const Vec3 p = view.transform_point(b.position);
    const Vec3 d = view.transform_vector(velocity);
    float sx = d.x * -p.z + p.x * d.z, sy = d.y * -p.z + p.y * d.z;
    if (sx * sx + sy * sy < 1e-12f) {
        sx = d.x;
        sy = d.y;
    }
    const float speed = math::length(d);
    const float across = std::sqrt(d.x * d.x + d.y * d.y);
    if (speed <= 0.0f || across <= 1e-6f * speed) {
        b.aspect = 1.0f; // moving straight along the view axis: no visible streak
        return;
    }
    b.rotation = std::atan2(-sx, sy);
    b.aspect = 1.0f + (b.aspect - 1.0f) * (across / speed); // foreshortened streak length
}

math::Vec4 flipbook_uv(const Billboard& b) {
    // Blended grids (negative, ADR-0493) carry the frame count above the grid; sprites (2D) show
    // the current frame without the cross-fade.
    const bool blended = b.grid < 0.0f;
    const float ag = std::abs(b.grid);
    if (!(ag >= 17.0f)) return {0, 0, 1, 1};
    const auto g = static_cast<std::uint32_t>(ag) % 256;
    const std::uint32_t cols = std::max<std::uint32_t>(1, g / 16), rows = std::max<std::uint32_t>(1, g % 16);
    const float frame = std::max(0.0f, b.frame);
    const auto f = static_cast<std::uint32_t>(blended ? std::floor(frame) : frame + 0.5f) % (cols * rows);
    const float c = static_cast<float>(f % cols), r = static_cast<float>(f / cols);
    const float fc = static_cast<float>(cols), fr = static_cast<float>(rows);
    return {c / fc, r / fr, (c + 1.0f) / fc, (r + 1.0f) / fr};
}

namespace {

// One octave of the curl of psi = (sin(k y + 2ph + 4.1), sin(k z + ph), sin(k x + 3ph + 1.7)):
// every component depends on one other axis only, so the divergence is exactly zero.
Vec3 curl_octave(Vec3 x, float k, float ph) {
    return {-std::cos(k * x.z + ph), -std::cos(k * x.x + 3.0f * ph + 1.7f), -std::cos(k * x.y + 2.0f * ph + 4.1f)};
}

// Orthonormal rotation for the second octave (rows), so the field is not axis aligned.
constexpr float kRot[3][3] = {{0.36f, 0.48f, -0.8f}, {-0.8f, 0.6f, 0.0f}, {0.48f, 0.64f, 0.6f}};

} // namespace

float turbulence_phase(const ParticleEmitterComponent& e, double time) {
    if (!std::isfinite(e.turbulence_speed) || !std::isfinite(time)) return 0.0f;
    return static_cast<float>(std::fmod(time * static_cast<double>(e.turbulence_speed), 2.0 * 3.14159265358979323846));
}

Vec3 turbulence_at(const ParticleEmitterComponent& e, const Vec3& position, float phase) {
    if (e.turbulence == 0.0f || !std::isfinite(e.turbulence)) return {};
    const float k = 2.0f * kPi * std::max(0.0f, e.turbulence_frequency);
    const Vec3 a = curl_octave(position, k, phase);
    const Vec3 r{kRot[0][0] * position.x + kRot[0][1] * position.y + kRot[0][2] * position.z,
                 kRot[1][0] * position.x + kRot[1][1] * position.y + kRot[1][2] * position.z,
                 kRot[2][0] * position.x + kRot[2][1] * position.y + kRot[2][2] * position.z};
    const Vec3 b = curl_octave(r, 2.13f * k, -phase);
    // Back to the original frame with the transpose (the field stays divergence-free).
    const Vec3 bb{kRot[0][0] * b.x + kRot[1][0] * b.y + kRot[2][0] * b.z, kRot[0][1] * b.x + kRot[1][1] * b.y + kRot[2][1] * b.z,
                  kRot[0][2] * b.x + kRot[1][2] * b.y + kRot[2][2] * b.z};
    return (a + bb * 0.5f) * (e.turbulence / 1.5f);
}

Vec3 force_field_acceleration(std::span<const ForceField> fields, const Vec3& p) {
    Vec3 a{};
    const std::size_t n = std::min(fields.size(), kMaxForceFields);
    for (std::size_t i = 0; i < n; ++i) {
        const ForceField& f = fields[i];
        const Vec3 d = p - f.position;
        const float dist = math::length(d);
        float w = 1.0f;
        if (f.shape == ForceFieldShape::Box) { // ADR-1287: inside the oriented box, fading to its faces
            const Vec3 h = f.half_extents;
            if (!(h.x > 0) || !(h.y > 0) || !(h.z > 0)) continue;
            const Vec3 fwd = math::cross(f.right, f.axis);
            const float u = std::fabs(math::dot(d, f.right)) / h.x, v = std::fabs(math::dot(d, f.axis)) / h.y,
                        s = std::fabs(math::dot(d, fwd)) / h.z;
            const float edge = std::max({u, v, s});
            if (edge > 1.0f) continue;
            if (f.falloff) w = 1.0f - edge;
        } else {
            if (f.radius > 0 && dist > f.radius) continue;
            if (f.falloff && f.radius > 0) w = 1.0f - dist / f.radius;
        }
        switch (f.kind) {
        case ForceFieldKind::Attract:
            if (dist > 1e-4f) a = a - d * (f.strength * w / dist);
            break;
        case ForceFieldKind::Vortex: {
            const Vec3 r = d - f.axis * math::dot(d, f.axis);
            const float rl = math::length(r);
            if (rl > 1e-4f) a = a + math::cross(f.axis, r) * (f.strength * w / rl) - r * (f.pull * w / rl);
            break;
        }
        case ForceFieldKind::Wind: a = a + f.axis * (f.strength * w); break;
        }
    }
    return a;
}

std::vector<ForceField> gather_force_fields(Scene& scene) {
    std::vector<ForceField> out;
    scene.world().each<ParticleForceFieldComponent>([&](Entity e, ParticleForceFieldComponent& c) {
        if (!c.enabled || out.size() >= kMaxForceFields) return;
        if (!std::isfinite(c.strength) || !std::isfinite(c.radius) || !std::isfinite(c.pull)) return;
        const Mat4 m = scene.world_matrix(e);
        ForceField f;
        f.position = m.transform_point({0, 0, 0});
        const Vec3 up = m.transform_vector({0, 1, 0});
        f.axis = math::length(up) > 1e-6f ? math::normalize(up) : Vec3{0, 1, 0};
        f.shape = c.shape;
        if (c.shape == ForceFieldShape::Box) { // ADR-1287
            const Vec3 x = m.transform_vector({1, 0, 0}), z = m.transform_vector({0, 0, 1});
            const Vec3 right = x - f.axis * math::dot(x, f.axis); // orthonormal even under shear
            f.right = math::length(right) > 1e-6f ? math::normalize(right) : Vec3{1, 0, 0};
            const auto half = [](float edge, float scale) {
                const float v = 0.5f * std::fabs(edge) * scale;
                return std::isfinite(v) ? v : 0.0f;
            };
            f.half_extents = {half(c.size.x, math::length(x)), half(c.size.y, math::length(up)), half(c.size.z, math::length(z))};
        }
        f.kind = c.kind;
        f.strength = c.strength;
        f.radius = std::max(0.0f, c.radius);
        f.falloff = c.falloff;
        f.pull = c.pull;
        out.push_back(f);
    });
    return out;
}

Color gpu_tint(const ParticleEmitterComponent& e, std::uint32_t slot, std::uint32_t serial) {
    if (!tint_varies(e)) return e.tint_min;
    // PCG-style integer hash, identical in particle_sim.comp.
    std::uint32_t h = slot * 747796405u + serial * 2891336453u + 1u;
    h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
    h = (h >> 22u) ^ h;
    return tint_mix(e, static_cast<float>(h >> 8u) * (1.0f / 16777216.0f));
}

void gpu_integrate(const ParticleEmitterComponent& e, GpuParticle& p, float dt, double time) {
    gpu_integrate(e, p, dt, time, {}, Mat4::identity());
}

void gpu_integrate(const ParticleEmitterComponent& e, GpuParticle& p, float dt, double time, std::span<const ForceField> fields,
                   const Mat4& world) {
    if (!(dt > 0.0f)) return;
    if (!e.force_fields) fields = {};
    const Mat4 to_local = !fields.empty() && !e.world_space ? math::inverse(world) : Mat4::identity();
    const int steps = math::ceil_to_int(dt * 30.0f, 1, 8);
    const float h = dt / static_cast<float>(steps);
    const float damping = e.drag > 0 ? std::exp(-e.drag * h) : 1.0f;
    float phase = turbulence_phase(e, time);
    const float dphase = std::isfinite(e.turbulence_speed) ? e.turbulence_speed * h : 0.0f;
    for (int i = 0; i < steps; ++i) {
        Vec3 a = e.gravity + turbulence_at(e, p.position, phase);
        if (!fields.empty()) {
            const Vec3 fa = force_field_acceleration(fields, e.world_space ? p.position : world.transform_point(p.position));
            a = a + (e.world_space ? fa : to_local.transform_vector(fa));
        }
        p.velocity = (p.velocity + a * h) * damping;
        const float t = p.life > 0 ? std::clamp(p.age / p.life, 0.0f, 1.0f) : 0.0f; // at the step's start
        p.position = p.position + p.velocity * (speed_at(e, t) * h);
        p.rotation += p.spin * spin_at(e, t) * h;
        p.age += h;
        phase += dphase;
    }
}

Color color_at(const ParticleEmitterComponent& e, float t) {
    const Color linear(math::lerp(e.color_start.r, e.color_end.r, t), math::lerp(e.color_start.g, e.color_end.g, t),
                       math::lerp(e.color_start.b, e.color_end.b, t), math::lerp(e.color_start.a, e.color_end.a, t));
    return scene::sample_gradient(e.color_over_life, t, kMaxCurveKeys, linear);
}

float size_at(const ParticleEmitterComponent& e, float t) {
    if (e.size_over_life.empty()) return math::lerp(e.size_start, e.size_end, t);
    return e.size_start * scene::sample_curve(e.size_over_life, t, kMaxCurveKeys, 1.0f);
}

float speed_at(const ParticleEmitterComponent& e, float t) {
    return e.speed_over_life.empty() ? 1.0f : scene::sample_curve(e.speed_over_life, t, kMaxCurveKeys, 1.0f);
}

float spin_at(const ParticleEmitterComponent& e, float t) {
    return e.spin_over_life.empty() ? 1.0f : scene::sample_curve(e.spin_over_life, t, kMaxCurveKeys, 1.0f);
}

float max_speed_scale(const ParticleEmitterComponent& e) {
    if (e.speed_over_life.empty()) return 1.0f;
    float m = 0;
    const std::size_t n = std::min(e.speed_over_life.size(), kMaxCurveKeys);
    for (std::size_t i = 0; i < n; ++i) m = std::max(m, std::fabs(e.speed_over_life[i].y));
    return std::isfinite(m) ? m : 0.0f;
}

float max_size(const ParticleEmitterComponent& e) {
    if (e.size_over_life.empty()) return std::max(e.size_start, e.size_end);
    // Piecewise linear: the extreme is at a key (the held end values are keys too).
    float m = 0;
    const std::size_t n = std::min(e.size_over_life.size(), kMaxCurveKeys);
    for (std::size_t i = 0; i < n; ++i) m = std::max(m, e.size_start * e.size_over_life[i].y);
    return std::isfinite(m) ? m : 0.0f;
}

bool has_mesh(const ParticleEmitterComponent& e) { return !e.mesh_asset.is_nil() || !e.mesh_primitive.empty(); }

bool simulated_on_gpu(const ParticleEmitterComponent& e) { return e.gpu && !has_mesh(e); }

Billboard gpu_billboard(const ParticleEmitterComponent& e, const GpuParticle& p, const Mat4& world, const Mat4& view) {
    Billboard b;
    if (!(p.age < p.life)) return b;
    const float t = std::clamp(p.age / p.life, 0.0f, 1.0f);
    const float intensity = std::max(0.0f, e.intensity);
    b.position = e.world_space ? p.position : world.transform_point(p.position);
    b.size = std::max(0.0f, size_at(e, t) * p.size_scale);
    const Color c = color_at(e, t);
    b.color = Color(c.r * intensity, c.g * intensity, c.b * intensity, std::clamp(c.a, 0.0f, 1.0f));
    b.rotation = p.rotation;
    const std::uint32_t cols = flipbook_columns_used(e), rows = flipbook_rows_used(e);
    if (cols * rows > 1) {
        b.grid = flipbook_grid(e);
        b.frame = e.flipbook_blend ? flipbook_frame_blended(e, p.age, p.life, static_cast<std::uint32_t>(p.start_frame))
                                   : static_cast<float>(flipbook_frame(e, p.age, p.life, static_cast<std::uint32_t>(p.start_frame)));
    }
    if (e.velocity_stretch > 0 && std::isfinite(e.velocity_stretch)) {
        const Vec3 v = (e.world_space ? p.velocity : world.transform_vector(p.velocity)) * speed_at(e, t);
        const float speed = math::length(v);
        if (b.size > 0 && speed > 1e-6f) {
            b.aspect = 1.0f + speed * e.velocity_stretch / b.size;
            b.rotation = std::atan2(-v.x, v.y);
            aim_stretched(b, v, view);
        }
    }
    return b;
}

namespace {

// Mesh particle world matrix (ADR-0215): translate to the particle, orient (tumble about the
// particle's axis by its rotation, or +Y along the motion when stretched), scale by its size.
Mat4 mesh_transform(const ParticleEmitterComponent& e, const Particle& p, const Billboard& b, const Vec3& velocity,
                    const Mat4& world) {
    math::Quat q = math::Quat::axis_angle(p.axis, p.rotation);
    const float speed = math::length(velocity);
    if (speed > 1e-6f) {
        const Vec3 d = velocity / speed;
        const Vec3 up{0, 1, 0};
        const float c = math::dot(up, d);
        const Vec3 ax = math::cross(up, d);
        const float s = math::length(ax);
        q = s > 1e-6f ? math::Quat::axis_angle(ax / s, std::atan2(s, c))
                      : (c > 0 ? math::Quat{} : math::Quat::axis_angle({1, 0, 0}, kPi));
        q = q * math::Quat::axis_angle(up, p.rotation); // roll about the motion keeps the tumble phase
    } else if (!e.world_space) {
        // Local-space emitters: particle orientations follow the emitter's rotation.
        const Mat4 r = Mat4::trs({}, q, Vec3{1});
        Mat4 rw = world;
        rw[3] = math::Vec4(0, 0, 0, 1);
        const Mat4 m = rw * r;
        return Mat4::trs(b.position, {}, Vec3{1}) * m * Mat4::trs({}, {}, Vec3{b.size});
    }
    return Mat4::trs(b.position, q, Vec3{b.size});
}

struct Counts {
    std::uint32_t spawned{0}, died{0};
    std::uint32_t queries{0}, collisions{0};
    std::uint32_t graph{0}; // ADR-2511: particles run through the update graph
    std::uint32_t graph_spawned{0}; // ADR-2514: newborns run through the spawn stage
};

std::uint32_t trail_capacity(const ParticleEmitterComponent& e) {
    if (!(e.trail_lifetime > 0) || !std::isfinite(e.trail_lifetime)) return 0;
    return std::clamp<std::uint32_t>(e.trail_max_points, 2, 64);
}

// Particles due this update (pending + bursts + rate); advances the cycle clock. `active` is
// false once a non-looping cycle has ended.
std::uint32_t schedule(const ParticleEmitterComponent& e, EmitterState& s, float dt, bool& active, std::uint32_t limit) {
    std::uint32_t spawn = s.pending;
    s.pending = 0;
    active = true;
    if (!e.emitting) return spawn;
    if (!s.started && e.start_delay > 0 && std::isfinite(e.start_delay) && s.delay_elapsed < e.start_delay) {
        s.delay_elapsed += dt; // ADR-0346: nothing is emitted until the delay has passed
        if (s.delay_elapsed < e.start_delay) return spawn;
    }
    const auto burst = s.spawn_scale >= 1.0f ? e.burst
                                              : static_cast<std::uint32_t>(std::lround(static_cast<double>(e.burst) * std::max(0.0f, s.spawn_scale)));
    if (!s.started) {
        s.started = true;
        s.time = 0;
        spawn += burst;
    } else {
        s.time += dt;
    }
    if (e.duration > 0 && s.time >= e.duration) {
        if (e.loop) {
            s.time = std::fmod(s.time, e.duration);
            spawn += burst;
        } else {
            active = false;
        }
    }
    if (active && e.rate > 0) {
        s.accumulator += e.rate * std::clamp(s.spawn_scale, 0.0f, 1.0f) * dt;
        const float whole = std::floor(s.accumulator);
        s.accumulator -= whole;
        spawn += static_cast<std::uint32_t>(std::min(whole, static_cast<float>(limit)));
    } else {
        s.accumulator = 0;
    }
    if (active && e.rate_over_distance > 0 && std::isfinite(e.rate_over_distance) && s.moved > 0) {
        s.distance_accumulator += e.rate_over_distance * s.moved * std::clamp(s.spawn_scale, 0.0f, 1.0f);
        const float whole = std::floor(s.distance_accumulator);
        s.distance_accumulator -= whole;
        spawn += static_cast<std::uint32_t>(std::min(whole, static_cast<float>(limit)));
    }
    return std::min(spawn, limit);
}

// Appends the particle's position when it moved far enough (dropping the oldest point when the
// block is full), then expires points older than the trail lifetime.
void record_trail(const ParticleEmitterComponent& e, Particle& p, TrailPoint* block, std::uint32_t cap) {
    const float min_d = std::max(0.0f, e.trail_min_distance);
    if (p.trail_count == 0 || math::length(p.position - block[p.trail_count - 1].position) >= min_d) {
        if (p.trail_count == cap) {
            std::copy(block + 1, block + cap, block);
            --p.trail_count;
        }
        block[p.trail_count++] = {p.position, p.age};
    }
    std::uint32_t drop = 0;
    while (drop < p.trail_count && p.age - block[drop].age > e.trail_lifetime) ++drop;
    if (drop > 0) {
        std::copy(block + drop, block + p.trail_count, block);
        p.trail_count -= drop;
    }
}

// SplitMix64 of (seed, particle id): the update graph's per-particle random number (ADR-2511).
std::uint64_t graph_hash(std::uint64_t seed, std::uint32_t id) {
    std::uint64_t z = seed + 0x9e3779b97f4a7c15ull * (static_cast<std::uint64_t>(id) + 1);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

Color graph_tinted(Color c, const Particle& p) {
    return {c.r * p.graph_color.r, c.g * p.graph_color.g, c.b * p.graph_color.b, c.a * p.graph_color.a};
}

Counts simulate(const ParticleEmitterComponent& e, EmitterState& s, const Mat4& world, float dt, std::uint64_t uuid_seed,
                const ParticleCollider* collider, std::span<const ForceField> all_fields) {
    const bool mesh = has_mesh(e);
    Counts counts;
    track_origin(s, world, std::max(0.0f, dt));
    const std::span<const ForceField> fields = e.force_fields ? all_fields : std::span<const ForceField>{};
    const Mat4 field_to_local = !fields.empty() && !e.world_space ? math::inverse(world) : Mat4::identity();
    if (!s.seeded) {
        const std::uint64_t seed = e.seed != 0 ? e.seed : uuid_seed;
        s.rng = Random(seed, 0x9e3779b97f4a7c15ull ^ seed);
        s.seeded = true;
    }
    dt = std::max(0.0f, dt);
    // Integrate and retire existing particles (swap-remove: order is irrelevant, the renderer sorts).
    const float damping = e.drag > 0 ? std::exp(-e.drag * dt) : 1.0f;
    const bool turbulent = e.turbulence != 0.0f && std::isfinite(e.turbulence);
    const float phase = turbulent ? turbulence_phase(e, s.clock) : 0.0f;
    s.clock += dt;
    const std::uint32_t cap = trail_capacity(e);
    if (cap != s.trail_cap) { // trails switched on/off or resized: restart every history
        s.trail_cap = cap;
        for (Particle& p : s.particles) p.trail_count = 0;
    }
    s.trail.resize(s.particles.size() * cap);
    s.events.clear();
    const bool sub = has_sub_emitter(e);
    const bool sub_death = sub && e.sub_emitter_trigger == SubEmitterTrigger::Death;
    const bool sub_collision = sub && e.sub_emitter_trigger == SubEmitterTrigger::Collision;
    const bool sub_event = sub && e.sub_emitter_trigger == SubEmitterTrigger::Event;
    // ADR-0306: CPU collision against the system's collider, tested in world space.
    const bool collide = e.collision && collider && *collider;
    const float bounce = std::isfinite(e.bounce) ? std::clamp(e.bounce, 0.0f, 1.0f) : 0.0f;
    const float keep_tangent = 1.0f - (std::isfinite(e.friction) ? std::clamp(e.friction, 0.0f, 1.0f) : 0.0f);
    const float life_loss = std::isfinite(e.collision_life_loss) ? std::clamp(e.collision_life_loss, 0.0f, 1.0f) : 0.0f;
    const Mat4 to_local = collide && !e.world_space ? math::inverse(world) : Mat4::identity();
    // ADR-2511: the update graph's per-step inputs.
    const graph::ParticleProgram* program = s.program.get();
    graph::ParticleGraphInput gin;
    graph::ParticleGraphOutput gout;
    if (program) {
        gin.emitter = e.world_space ? world.transform_point({0, 0, 0}) : Vec3{};
        gin.time = static_cast<float>(s.clock);
        gin.dt = dt;
    }
    const std::uint64_t graph_seed = e.seed != 0 ? e.seed : uuid_seed;
    for (std::size_t i = 0; i < s.particles.size();) {
        Particle& p = s.particles[i];
        const float t0 = clamp01(p.age / p.life); // over-life motion curves at the step's start
        const float speed_scale = speed_at(e, t0);
        p.age += dt;
        if (p.age >= p.life) {
            if (sub_death) {
                // Where the particle would be at the end of the step it dies in.
                const Vec3 at = p.position + p.velocity * (speed_scale * dt);
                push_event(e, s, e.world_space ? at : world.transform_point(at), e.world_space ? p.velocity : world.transform_vector(p.velocity));
            }
            const std::size_t last = s.particles.size() - 1;
            if (cap > 0 && i != last) std::copy_n(s.trail.begin() + static_cast<std::ptrdiff_t>(last * cap), cap, s.trail.begin() + static_cast<std::ptrdiff_t>(i * cap));
            p = s.particles.back();
            s.particles.pop_back();
            ++counts.died;
            continue;
        }
        Vec3 accel = turbulent ? e.gravity + turbulence_at(e, p.position, phase) : e.gravity;
        if (!fields.empty()) {
            const Vec3 fa = force_field_acceleration(fields, e.world_space ? p.position : world.transform_point(p.position));
            accel = accel + (e.world_space ? fa : field_to_local.transform_vector(fa));
        }
        p.velocity = (p.velocity + accel * dt) * damping;
        if (program && program->has_update()) {
            gin.position = p.position;
            gin.velocity = p.velocity;
            gin.age = p.age;
            gin.life = p.life;
            gin.random = static_cast<float>(graph_hash(graph_seed, p.id) >> 40) * (1.0f / 16777216.0f);
            gin.size = p.graph_size;
            gin.color = p.graph_color;
            gin.index = static_cast<float>(p.id);
            gin.custom = p.graph_custom;
            program->run(gin, gout, s.graph_registers);
            ++counts.graph;
            if (gout.has_acceleration) p.velocity = p.velocity + gout.acceleration * dt;
            if (gout.has_velocity) p.velocity = gout.velocity;
            if (gout.has_size) p.graph_size = gout.size;
            if (gout.has_color) p.graph_color = gout.color;
            if (gout.has_custom) p.graph_custom = gout.custom;
            if (gout.has_event) {
                if (sub_event && gout.event && !p.graph_event)
                    push_event(e, s, e.world_space ? p.position : world.transform_point(p.position),
                               e.world_space ? p.velocity : world.transform_vector(p.velocity));
                p.graph_event = gout.event;
            }
            if (gout.has_kill && gout.kill) {
                if (sub_death) push_event(e, s, e.world_space ? p.position : world.transform_point(p.position),
                                          e.world_space ? p.velocity : world.transform_vector(p.velocity));
                const std::size_t last = s.particles.size() - 1;
                if (cap > 0 && i != last) std::copy_n(s.trail.begin() + static_cast<std::ptrdiff_t>(last * cap), cap, s.trail.begin() + static_cast<std::ptrdiff_t>(i * cap));
                p = s.particles.back();
                s.particles.pop_back();
                ++counts.died;
                continue;
            }
        }
        const Vec3 from = p.position;
        p.position = p.position + p.velocity * (speed_scale * dt);
        if (collide && math::length(p.position - from) > 1e-7f) {
            const Vec3 wf = e.world_space ? from : world.transform_point(from);
            const Vec3 wt = e.world_space ? p.position : world.transform_point(p.position);
            ParticleHit hit;
            ++counts.queries;
            if ((*collider)(wf, wt, hit) && std::isfinite(hit.point.x) && std::isfinite(hit.point.y) && std::isfinite(hit.point.z)) {
                ++counts.collisions;
                Vec3 n = math::length(hit.normal) > 1e-6f ? math::normalize(hit.normal) : math::normalize(wf - wt);
                const Vec3 wv = e.world_space ? p.velocity : world.transform_vector(p.velocity);
                if (math::dot(n, wv) > 0) n = n * -1.0f; // face the incoming particle
                const float vn = math::dot(wv, n);
                const Vec3 reflected = (wv - n * vn) * keep_tangent - n * (vn * bounce);
                const Vec3 rest = hit.point + n * 1e-3f; // just off the surface so the next step starts outside
                if (sub_collision) push_event(e, s, hit.point, wv);
                p.position = e.world_space ? rest : to_local.transform_point(rest);
                p.velocity = e.world_space ? reflected : to_local.transform_vector(reflected);
                if (life_loss > 0) p.age = std::min(p.life, p.age + life_loss * p.life);
                if (e.collision_kill || p.age >= p.life) {
                    if (sub_death) push_event(e, s, hit.point, wv);
                    const std::size_t last = s.particles.size() - 1;
                    if (cap > 0 && i != last) std::copy_n(s.trail.begin() + static_cast<std::ptrdiff_t>(last * cap), cap, s.trail.begin() + static_cast<std::ptrdiff_t>(i * cap));
                    p = s.particles.back();
                    s.particles.pop_back();
                    ++counts.died;
                    continue;
                }
            }
        }
        p.rotation += p.spin * spin_at(e, t0) * dt;
        if (cap > 0) record_trail(e, p, s.trail.data() + i * cap, cap);
        ++i;
    }

    // Emission.
    bool active = true;
    std::uint32_t spawn = schedule(e, s, dt, active, kHardCap);
    if (e.emitting) s.finished = !active && s.particles.empty() && spawn == 0;
    const std::uint32_t max_alive = std::min(e.max_particles, kHardCap);
    const std::uint32_t room = max_alive > s.particles.size() ? max_alive - static_cast<std::uint32_t>(s.particles.size()) : 0;
    spawn = std::min(spawn, room);
    // The simulation budget (ADR-0213) caps regular and sub-emitter spawns together.
    std::uint32_t wanted_sub = 0;
    for (const SubEvent& ev : s.incoming) wanted_sub = std::min(room - spawn, wanted_sub + ev.count);
    const std::uint32_t wanted = spawn + wanted_sub;
    const std::uint32_t allowed = std::min(wanted, s.budget_room);
    s.budget_denied = wanted - allowed;
    const std::uint32_t budget_room = allowed;
    spawn = std::min(spawn, budget_room);
    std::uint32_t sub_spawn = 0; // particles requested by sources' events, within the remaining room
    for (const SubEvent& ev : s.incoming) sub_spawn = std::min(budget_room - spawn, sub_spawn + ev.count);
    const float life_lo = std::max(0.001f, std::min(e.lifetime_min, e.lifetime_max));
    const float life_hi = std::max(life_lo, std::max(e.lifetime_min, e.lifetime_max));
    const float spin_to_rad = kPi / 180.0f;
    const float inherit = std::isfinite(e.inherit_velocity) ? e.inherit_velocity : 0.0f;
    const Vec3 inherited = e.world_space ? s.emitter_velocity * inherit : Vec3{};
    s.trail.reserve((s.particles.size() + spawn + sub_spawn) * cap);
    std::size_t event = 0;
    std::uint32_t event_used = 0;
    // ADR-2514: the graph's Spawn stage sees each newborn after the emitter has placed it.
    const graph::ParticleProgram* spawner = s.program && s.program->has_spawn() ? s.program.get() : nullptr;
    graph::ParticleGraphInput born;
    graph::ParticleSpawnOutput start;
    if (spawner) {
        born.emitter = e.world_space ? world.transform_point({0, 0, 0}) : Vec3{};
        born.time = static_cast<float>(s.clock);
        born.dt = dt;
    }
    for (std::uint32_t i = 0; i < spawn + sub_spawn; ++i) {
        const SubEvent* ev = nullptr;
        if (i >= spawn) { // sub-emitter spawns follow the regular ones, event by event
            while (event_used >= s.incoming[event].count) {
                ++event;
                event_used = 0;
            }
            ev = &s.incoming[event];
            ++event_used;
        }
        Vec3 pos, dir;
        sample_shape(e, s.rng, pos, dir);
        const float speed = s.rng.range_float(std::min(e.speed_min, e.speed_max), std::max(e.speed_min, e.speed_max));
        Particle p;
        p.life = s.rng.range_float(life_lo, life_hi);
        p.rotation = s.rng.next_float() * 2.0f * kPi;
        p.spin = s.rng.range_float(e.spin_min, e.spin_max) * spin_to_rad;
        p.size_scale = 1.0f - clamp01(e.size_variation) * s.rng.next_float();
        // Drawn only when used, so emitters without the option keep their exact random sequence.
        if (e.flipbook_random_start) {
            const std::uint32_t n = flipbook_frame_count(e);
            if (n > 1) p.start_frame = std::min(n - 1, static_cast<std::uint32_t>(s.rng.next_float() * static_cast<float>(n)));
        }
        if (mesh) { // uniform on the sphere
            const float z = s.rng.next_float() * 2.0f - 1.0f, a = s.rng.next_float() * 2.0f * kPi;
            const float r = std::sqrt(std::max(0.0f, 1.0f - z * z));
            p.axis = {r * std::cos(a), r * std::sin(a), z};
        }
        if (ev != nullptr) {
            place_sub(e, world, *ev, pos, dir, speed, p.position, p.velocity);
        } else if (e.world_space) {
            p.position = world.transform_point(pos);
            p.velocity = math::normalize(world.transform_vector(dir)) * speed + inherited;
            // Spread a moving emitter's spawns back along this update's path, so fast emitters
            // (and emission over distance) leave an even stream rather than clumps.
            if (s.moved > 0 && spawn > 1) p.position = p.position - s.emitter_velocity * (dt * (1.0f - static_cast<float>(i + 1) / static_cast<float>(spawn)));
        } else {
            p.position = pos;
            p.velocity = dir * speed;
        }
        // Drawn only when the tints differ, so other emitters keep their exact random sequence.
        p.tint = tint_varies(e) ? tint_mix(e, s.rng.next_float()) : e.tint_min;
        p.id = s.next_id++;
        if (spawner) {
            born.position = p.position;
            born.velocity = p.velocity;
            born.age = 0;
            born.life = p.life;
            born.random = static_cast<float>(graph_hash(graph_seed, p.id) >> 40) * (1.0f / 16777216.0f);
            born.size = 1;
            born.color = {1, 1, 1, 1};
            born.index = static_cast<float>(p.id);
            spawner->spawn(born, start, s.graph_registers);
            ++counts.graph_spawned;
            if (start.has_position) p.position = start.position;
            if (start.has_velocity) p.velocity = start.velocity;
            if (start.has_life) p.life = start.life;
            if (start.has_size) p.graph_size = start.size;
            if (start.has_color) p.graph_color = start.color;
            if (start.has_custom) p.graph_custom = start.custom;
        }
        if (sub && e.sub_emitter_trigger == SubEmitterTrigger::Birth)
            push_event(e, s, e.world_space ? p.position : world.transform_point(p.position), e.world_space ? p.velocity : world.transform_vector(p.velocity));
        s.particles.push_back(p);
        if (cap > 0) {
            s.trail.resize(s.particles.size() * cap);
            record_trail(e, s.particles.back(), s.trail.data() + (s.particles.size() - 1) * cap, cap);
        }
    }
    s.trail.resize(s.particles.size() * cap);
    s.incoming.clear();
    spawn += sub_spawn;
    counts.spawned = spawn;
    s.emitted += spawn;

    // Billboards in world space.
    s.billboards.resize(s.particles.size());
    const bool stretched = e.velocity_stretch > 0 && std::isfinite(e.velocity_stretch);
    s.velocities.resize(stretched ? s.particles.size() : 0);
    s.mesh_transforms.resize(mesh ? s.particles.size() : 0);
    s.bounds = {};
    const float intensity = std::max(0.0f, e.intensity);
    const std::uint32_t cols = flipbook_columns_used(e), rows = flipbook_rows_used(e);
    const bool flipbook = cols * rows > 1;
    const float grid = flipbook_grid(e);
    s.lights.clear();
    const float light_ratio = std::isfinite(e.lights) ? clamp01(e.lights) : 0.0f;
    const std::uint32_t light_max = light_ratio > 0 ? std::min(e.light_max, kMaxEmitterLights) : 0u;
    for (std::size_t i = 0; i < s.particles.size(); ++i) {
        const Particle& p = s.particles[i];
        const float t = clamp01(p.age / p.life);
        Billboard& b = s.billboards[i];
        if (s.lights.size() < light_max && light_carrier(p.id, light_ratio)) {
            const Color c = graph_tinted(color_at(e, t), p);
            ParticleLight l;
            l.position = e.world_space ? p.position : world.transform_point(p.position);
            l.color = e.light_particle_color ? Color(c.r * p.tint.r, c.g * p.tint.g, c.b * p.tint.b, 1) : Color(e.light_color.r, e.light_color.g, e.light_color.b, 1);
            l.intensity = std::max(0.0f, std::isfinite(e.light_intensity) ? e.light_intensity : 0.0f) * clamp01(c.a * p.tint.a);
            float range = std::max(0.0f, std::isfinite(e.light_range) ? e.light_range : 0.0f);
            if (e.light_size_range && e.size_start > 0) range *= std::max(0.0f, size_at(e, t) * p.size_scale * p.graph_size) / e.size_start;
            l.range = range;
            if (l.intensity > 0 && l.range > 0) s.lights.push_back(l);
        }
        b.position = e.world_space ? p.position : world.transform_point(p.position);
        b.size = std::max(0.0f, size_at(e, t) * p.size_scale * p.graph_size);
        const Color c = graph_tinted(color_at(e, t), p);
        b.color = Color(c.r * p.tint.r * intensity, c.g * p.tint.g * intensity, c.b * p.tint.b * intensity, clamp01(c.a * p.tint.a));
        b.rotation = p.rotation;
        b.frame = !flipbook            ? 0.0f
                  : e.flipbook_blend ? flipbook_frame_blended(e, p.age, p.life, p.start_frame)
                                     : static_cast<float>(flipbook_frame(e, p.age, p.life, p.start_frame));
        b.grid = grid;
        b.aspect = 0;
        float extent = b.size;
        if (stretched) {
            const Vec3 v = (e.world_space ? p.velocity : world.transform_vector(p.velocity)) * speed_at(e, t);
            s.velocities[i] = v;
            const float speed = math::length(v);
            if (b.size > 0 && speed > 1e-6f) {
                b.aspect = 1.0f + speed * e.velocity_stretch / b.size;
                // Up axis along the velocity's XY direction: right for 2D and for a camera looking
                // down -Z; 3D views re-aim it at the camera with velocities.
                b.rotation = std::atan2(-v.x, v.y);
                extent = b.size * b.aspect;
            }
        }
        const Vec3 half{extent * 0.5f};
        s.bounds.expand(b.position - half);
        s.bounds.expand(b.position + half);
        if (mesh) s.mesh_transforms[i] = mesh_transform(e, p, b, stretched ? s.velocities[i] : Vec3{}, world);
    }

    // Trails: recorded points from tail to head, then the particle's current position.
    s.ribbon_points.clear();
    s.ribbon_strips.clear();
    if (cap > 0) {
        const float head_w = std::max(0.0f, e.trail_width), end_w = std::max(0.0f, e.trail_width_end);
        const float end_a = clamp01(e.trail_alpha_end);
        for (std::size_t i = 0; i < s.particles.size(); ++i) {
            const Particle& p = s.particles[i];
            const Billboard& b = s.billboards[i];
            const TrailPoint* block = s.trail.data() + i * cap;
            const auto first = static_cast<std::uint32_t>(s.ribbon_points.size());
            const auto add = [&](const Vec3& sim_pos, float point_age) {
                const float v = clamp01((p.age - point_age) / e.trail_lifetime);
                RibbonPoint r;
                r.position = e.world_space ? sim_pos : world.transform_point(sim_pos);
                r.width = b.size * head_w * math::lerp(1.0f, end_w, v);
                r.color = Color(b.color.r, b.color.g, b.color.b, b.color.a * math::lerp(1.0f, end_a, v));
                r.v = v;
                s.ribbon_points.push_back(r);
                const Vec3 half{r.width * 0.5f};
                s.bounds.expand(r.position - half);
                s.bounds.expand(r.position + half);
            };
            for (std::uint32_t k = 0; k < p.trail_count; ++k) add(block[k].position, block[k].age);
            // The newest recorded point may be the current position (just recorded); skip duplicates.
            if (p.trail_count == 0 || math::length(p.position - block[p.trail_count - 1].position) > 1e-6f) add(p.position, p.age);
            const auto n = static_cast<std::uint32_t>(s.ribbon_points.size()) - first;
            if (n >= 2) s.ribbon_strips.push_back(n);
            else s.ribbon_points.resize(first);
        }
    }
    if (!e.trail_billboards && cap > 0) {
        // Trails only: keep the bounds of the trails, drop the heads.
        s.billboards.clear();
        s.velocities.clear();
        s.mesh_transforms.clear();
        s.bounds = {};
        for (const RibbonPoint& r : s.ribbon_points) {
            const Vec3 half{r.width * 0.5f};
            s.bounds.expand(r.position - half);
            s.bounds.expand(r.position + half);
        }
    }
    return counts;
}

void reset_book(GpuBook& g, std::uint32_t capacity) {
    g.capacity = capacity;
    ++g.generation;
    g.live.clear();
    g.free.resize(capacity);
    for (std::uint32_t i = 0; i < capacity; ++i) g.free[i] = capacity - 1 - i; // slot 0 on top
    g.records.clear();
    g.head = 0;
    g.boxes.clear();
}

using DeathHeap = std::greater<std::pair<double, std::uint32_t>>;

// Conservative world bounds of everything a GPU emitter can have alive: the boxes of spawn
// positions still referenced, grown by the farthest a particle can travel in its longest life
// (speed plus constant acceleration, ignoring drag) and its largest drawn extent.
Aabb gpu_bounds(const ParticleEmitterComponent& e, const GpuBook& g, const Mat4& world, float life_hi) {
    Aabb box;
    for (const auto& b : g.boxes) {
        box.expand(b.second.min);
        box.expand(b.second.max);
    }
    if (!box.valid()) return box;
    const float scale = max_speed_scale(e);
    const float speed = std::max(std::fabs(e.speed_min), std::fabs(e.speed_max)) * scale;
    const float accel = (math::length(e.gravity) + (std::isfinite(e.turbulence) ? std::fabs(e.turbulence) : 0.0f)) * scale;
    const float travel = speed * life_hi + 0.5f * accel * life_hi * life_hi;
    const float largest = max_size(e);
    float extent = largest * 0.5f;
    if (e.velocity_stretch > 0 && std::isfinite(e.velocity_stretch)) extent += (speed + accel * life_hi) * e.velocity_stretch;
    // Trails (ADR-0110) lie on positions the particles already passed, inside the travel box; only
    // their width can reach further out.
    if (trail_capacity(e) > 0) extent = std::max(extent, largest * 0.5f * std::max(0.0f, e.trail_width));
    const Vec3 grow{travel + extent};
    box.min = box.min - grow;
    box.max = box.max + grow;
    return e.world_space ? box : box.transformed(world);
}

Counts simulate_gpu(const ParticleEmitterComponent& e, EmitterState& s, const Mat4& world, float dt, std::uint64_t uuid_seed) {
    Counts counts;
    GpuBook& g = s.book;
    track_origin(s, world, std::max(0.0f, std::isfinite(dt) ? dt : 0.0f));
    const float inherit = std::isfinite(e.inherit_velocity) ? e.inherit_velocity : 0.0f;
    const Vec3 inherited = e.world_space ? s.emitter_velocity * inherit : Vec3{};
    if (!s.seeded) {
        const std::uint64_t seed = e.seed != 0 ? e.seed : uuid_seed;
        s.rng = Random(seed, 0x9e3779b97f4a7c15ull ^ seed);
        s.seeded = true;
    }
    if (g.instance == 0) g.instance = g_instances.fetch_add(1, std::memory_order_relaxed);
    dt = std::max(0.0f, std::isfinite(dt) ? dt : 0.0f);
    const std::uint32_t capacity = std::clamp<std::uint32_t>(e.max_particles, 1, kMaxGpuParticles);
    if (capacity != g.capacity) reset_book(g, capacity);
    const double t0 = g.time, t1 = t0 + static_cast<double>(dt);
    g.time = t1;
    s.clock = t1;
    // Retire every particle whose life ends by the end of this step.
    while (!g.live.empty() && g.live.front().first <= t1) {
        std::pop_heap(g.live.begin(), g.live.end(), DeathHeap{});
        g.free.push_back(g.live.back().second);
        g.live.pop_back();
        ++counts.died;
    }
    bool active = true;
    std::uint32_t spawn = schedule(e, s, dt, active, kMaxGpuParticles);
    spawn = std::min<std::uint32_t>(spawn, static_cast<std::uint32_t>(g.free.size()));
    std::uint32_t sub_spawn = 0;
    const auto free_after = static_cast<std::uint32_t>(g.free.size()) - spawn;
    for (const SubEvent& ev : s.incoming) sub_spawn = std::min(free_after, sub_spawn + ev.count);
    s.events.clear(); // GPU emitters cannot be sources: particle positions live on the GPU
    const float life_lo = std::max(0.001f, std::min(e.lifetime_min, e.lifetime_max));
    const float life_hi = std::max(life_lo, std::max(e.lifetime_min, e.lifetime_max));
    const float spin_to_rad = kPi / 180.0f;
    const Mat4 prev = g.has_prev ? g.prev_world : world;
    Aabb spawn_box;
    double last_death = t1;
    std::size_t event = 0;
    std::uint32_t event_used = 0;
    for (std::uint32_t i = 0; i < spawn + sub_spawn; ++i) {
        const SubEvent* ev = nullptr;
        if (i >= spawn) { // sub-emitter spawns start at the beginning of the step, at the event
            while (event_used >= s.incoming[event].count) {
                ++event;
                event_used = 0;
            }
            ev = &s.incoming[event];
            ++event_used;
        }
        // Spread the step's spawns over its duration; a moving emitter leaves an even stream.
        const float frac = ev != nullptr ? 0.0f : static_cast<float>(i + 1) / static_cast<float>(spawn);
        const double ts = t0 + static_cast<double>(dt) * static_cast<double>(frac);
        Mat4 w = world;
        w[3] = math::Vec4(math::lerp(prev[3].x, world[3].x, frac), math::lerp(prev[3].y, world[3].y, frac),
                          math::lerp(prev[3].z, world[3].z, frac), 1.0f);
        Vec3 pos, dir;
        sample_shape(e, s.rng, pos, dir);
        const float speed = s.rng.range_float(std::min(e.speed_min, e.speed_max), std::max(e.speed_min, e.speed_max));
        GpuParticle p;
        p.life = s.rng.range_float(life_lo, life_hi);
        p.rotation = s.rng.next_float() * 2.0f * kPi;
        p.spin = s.rng.range_float(e.spin_min, e.spin_max) * spin_to_rad;
        p.size_scale = 1.0f - clamp01(e.size_variation) * s.rng.next_float();
        if (e.flipbook_random_start) {
            const std::uint32_t n = flipbook_frame_count(e);
            if (n > 1) p.start_frame = static_cast<float>(std::min(n - 1, static_cast<std::uint32_t>(s.rng.next_float() * static_cast<float>(n))));
        }
        if (ev != nullptr) {
            Vec3 pp, pv;
            place_sub(e, world, *ev, pos, dir, speed, pp, pv);
            p.position = pp;
            p.velocity = pv;
        } else if (e.world_space) {
            p.position = w.transform_point(pos);
            p.velocity = math::normalize(w.transform_vector(dir)) * speed + inherited;
        } else {
            p.position = pos;
            p.velocity = dir * speed;
        }
        const std::uint32_t slot = g.free.back();
        g.free.pop_back();
        p.meta[0] = slot;
        const double death = ts + static_cast<double>(p.life);
        last_death = std::max(last_death, death);
        g.live.emplace_back(death, slot);
        std::push_heap(g.live.begin(), g.live.end(), DeathHeap{});
        g.records.push_back({p, g.spawned++, ts});
        spawn_box.expand(p.position);
    }
    s.incoming.clear();
    spawn += sub_spawn;
    if (spawn > 0) g.boxes.emplace_back(last_death, spawn_box);
    while (!g.boxes.empty() && g.boxes.front().first <= t1) g.boxes.pop_front();
    // Keep records of particles that may still be alive, bounded; compact the vector lazily.
    while (g.head < g.records.size() &&
           (g.records[g.head].time + static_cast<double>(g.records[g.head].particle.life) <= t1 || g.records.size() - g.head > kMaxRetainedRecords))
        ++g.head;
    if (g.head > 0 && g.head * 2 >= g.records.size()) {
        g.records.erase(g.records.begin(), g.records.begin() + static_cast<std::ptrdiff_t>(g.head));
        g.head = 0;
    }
    g.prev_world = world;
    g.has_prev = true;
    counts.spawned = spawn;
    s.emitted += spawn;
    if (e.emitting) s.finished = !active && g.live.empty() && spawn == 0;
    s.bounds = gpu_bounds(e, g, world, life_hi);
    GpuEmitterView& v = g.view;
    v.key = uuid_seed;
    v.instance = g.instance;
    v.generation = g.generation;
    v.capacity = g.capacity;
    v.alive = static_cast<std::uint32_t>(g.live.size());
    v.time = g.time;
    v.spawned = g.spawned;
    v.records = std::span<const GpuSpawnRecord>(g.records).subspan(g.head);
    v.world = world;
    return counts;
}

// Switching paths drops the other path's particles.
void switch_path(EmitterState& s, bool gpu) {
    if (s.gpu == gpu) return;
    s.gpu = gpu;
    s.particles.clear();
    s.lights.clear();
    s.billboards.clear();
    s.velocities.clear();
    s.mesh_transforms.clear();
    s.trail.clear();
    s.ribbon_points.clear();
    s.ribbon_strips.clear();
    s.bounds = {};
    if (s.book.capacity > 0) reset_book(s.book, s.book.capacity);
}

std::uint64_t seed_of(const Uuid& u, Entity e) {
    const std::uint64_t base = u.is_nil() ? (static_cast<std::uint64_t>(e.index) + 1) * 0x2545f4914f6cdd1dull : u.hi ^ (u.lo * 0x9e3779b97f4a7c15ull);
    return base == 0 ? 1 : base;
}

} // namespace

struct ParticleSystem::Work {
    Entity entity;
    const ParticleEmitterComponent* emitter{nullptr};
    EmitterState* state{nullptr};
    Mat4 world;
    std::uint64_t seed{0};
    Counts counts;
    bool skipped{false}; // throttled and waiting for its next step (ADR-0210)
};

namespace {

// Kills every particle and restarts the cycle (reset(), and LOD culling).
void clear_state(EmitterState& s) {
    s.particles.clear();
    s.lights.clear();
    s.billboards.clear();
    s.velocities.clear();
    s.mesh_transforms.clear();
    s.trail.clear();
    s.ribbon_points.clear();
    s.ribbon_strips.clear();
    s.bounds = {};
    s.started = false;
    s.finished = false;
    s.time = 0;
    s.accumulator = 0;
    s.lod_accumulator = 0;
    s.pending = 0;
    s.events.clear();
    s.incoming.clear();
    s.delay_elapsed = 0;
    s.has_origin = false;
    s.distance_accumulator = 0;
    s.prewarmed = false;
    if (s.book.capacity > 0) reset_book(s.book, s.book.capacity);
    s.book.view.generation = s.book.generation;
    s.book.view.alive = 0;
    s.book.view.records = {};
}

// Bounds used for the off-screen test: the particles' bounds, or the emission volume when empty.
Aabb visibility_bounds(const ParticleEmitterComponent& e, const EmitterState& s, const Mat4& world) {
    if (s.bounds.valid()) return s.bounds;
    const float r = std::max({0.0f, std::isfinite(e.radius) ? e.radius : 0.0f, 0.5f * std::max({e.box.x, e.box.y, e.box.z})}) +
                    max_size(e) + 0.5f;
    const Vec3 c = world.transform_point({0, 0, 0});
    return {c - Vec3{r}, c + Vec3{r}};
}

// Level an emitter runs at for these viewers (ADR-0210).
Lod choose_lod(const ParticleEmitterComponent& e, const EmitterState& s, const Mat4& world, std::span<const ParticleViewer> viewers,
               float& distance) {
    distance = -1;
    if (viewers.empty()) return Lod::Full;
    const Vec3 p = world.transform_point({0, 0, 0});
    float d2 = std::numeric_limits<float>::max();
    for (const ParticleViewer& v : viewers) {
        const Vec3 d = v.position - p;
        d2 = std::min(d2, math::dot(d, d));
    }
    distance = std::sqrt(d2);
    if (e.cull_distance > 0 && distance > e.cull_distance) return Lod::Culled;
    bool far = e.lod_distance > 0 && distance > e.lod_distance;
    if (e.offscreen != Offscreen::Simulate) {
        const Aabb box = visibility_bounds(e, s, world);
        bool seen = false;
        for (const ParticleViewer& v : viewers) seen = seen || !v.has_frustum || v.frustum.intersects(box);
        if (!seen) {
            if (e.offscreen == Offscreen::Pause) return Lod::Paused;
            far = true;
        }
    }
    return far ? Lod::Throttled : Lod::Full;
}

} // namespace

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<ParticleEmitterComponent>("ParticleEmitter", "Effects")
            .field(&ParticleEmitterComponent::emitting, "emitting")
            .field(&ParticleEmitterComponent::visible, "visible", {.tooltip = "Off: keeps simulating but is not drawn"})
            .field(&ParticleEmitterComponent::loop, "loop")
            .field(&ParticleEmitterComponent::world_space, "world_space", {.tooltip = "Off: particles follow the entity"})
            .field(&ParticleEmitterComponent::duration, "duration", {.min = 0, .max = 1e4f, .speed = 0.05f, .tooltip = "Cycle length in seconds; 0 = forever"})
            .field(&ParticleEmitterComponent::rate, "rate", {.min = 0, .max = 1e5f, .speed = 0.5f, .tooltip = "particles per second"})
            .field(&ParticleEmitterComponent::burst, "burst", {.min = 0, .max = 65536, .tooltip = "Particles at the start of each cycle"})
            .field(&ParticleEmitterComponent::max_particles, "max_particles", {.min = 1, .max = static_cast<float>(kMaxGpuParticles), .tooltip = "CPU emitters stop at 65536"})
            .field(&ParticleEmitterComponent::lifetime_min, "lifetime_min", {.min = 0.001f, .max = 1e3f, .speed = 0.01f, .tooltip = "seconds"})
            .field(&ParticleEmitterComponent::lifetime_max, "lifetime_max", {.min = 0.001f, .max = 1e3f, .speed = 0.01f, .tooltip = "seconds"})
            .enumeration(&ParticleEmitterComponent::shape, "shape", {"point", "sphere", "cone", "box", "hemisphere", "ring", "line"})
            .field(&ParticleEmitterComponent::radius, "radius", {.min = 0, .max = 1e3f, .speed = 0.01f})
            .field(&ParticleEmitterComponent::angle, "angle", {.min = 0, .max = 180, .speed = 0.5f, .hint = "degrees"})
            .field(&ParticleEmitterComponent::box, "box", {.speed = 0.05f, .tooltip = "Box: full size; Line: length along X"})
            .field(&ParticleEmitterComponent::ring_outward, "ring_outward", {.tooltip = "Ring: particles leave outward (shockwaves) instead of upward"})
            .field(&ParticleEmitterComponent::start_delay, "start_delay", {.min = 0, .max = 1e4f, .speed = 0.05f, .tooltip = "Seconds after play before the effect starts"})
            .field(&ParticleEmitterComponent::prewarm, "prewarm", {.tooltip = "Looping effects start fully developed (smoke already rising, rain already falling)"})
            .field(&ParticleEmitterComponent::rate_over_distance, "rate_over_distance", {.min = 0, .max = 1e4f, .speed = 0.1f, .tooltip = "Extra particles per metre the emitter moves (dust behind a runner, tyre smoke)"})
            .field(&ParticleEmitterComponent::inherit_velocity, "inherit_velocity", {.min = -10, .max = 10, .speed = 0.01f, .tooltip = "Fraction of the emitter's own velocity given to new particles (world space)"})
            .field(&ParticleEmitterComponent::tint_min, "tint_min", {.tooltip = "Each particle is tinted by a random mix of Tint Min and Tint Max"})
            .field(&ParticleEmitterComponent::tint_max, "tint_max", {.tooltip = "Each particle is tinted by a random mix of Tint Min and Tint Max"})
            .field(&ParticleEmitterComponent::force_fields, "force_fields", {.tooltip = "Pushed by Particle Force Fields in the scene"})
            .field(&ParticleEmitterComponent::lights, "lights", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Share of particles that light their surroundings (0 = none; CPU emitters)"})
            .field(&ParticleEmitterComponent::light_max, "light_max", {.min = 0, .max = 32, .tooltip = "Most lights this emitter adds at once (each costs like a point light)"})
            .field(&ParticleEmitterComponent::light_range, "light_range", {.min = 0, .max = 100, .speed = 0.05f})
            .field(&ParticleEmitterComponent::light_intensity, "light_intensity", {.min = 0, .max = 1000, .speed = 0.05f, .tooltip = "Fades with the particle's alpha"})
            .field(&ParticleEmitterComponent::light_particle_color, "light_particle_color", {.tooltip = "Lights take the particle's colour; off = Light Color"})
            .field(&ParticleEmitterComponent::light_color, "light_color")
            .field(&ParticleEmitterComponent::light_size_range, "light_size_range", {.tooltip = "Range grows and shrinks with the particle"})
            .field(&ParticleEmitterComponent::speed_min, "speed_min", {.min = -1e3f, .max = 1e3f, .speed = 0.05f})
            .field(&ParticleEmitterComponent::speed_max, "speed_max", {.min = -1e3f, .max = 1e3f, .speed = 0.05f})
            .field(&ParticleEmitterComponent::gravity, "gravity", {.speed = 0.05f, .tooltip = "m/s^2"})
            .field(&ParticleEmitterComponent::drag, "drag", {.min = 0, .max = 100, .speed = 0.01f})
            .field(&ParticleEmitterComponent::size_start, "size_start", {.min = 0, .max = 1e3f, .speed = 0.005f})
            .field(&ParticleEmitterComponent::size_end, "size_end", {.min = 0, .max = 1e3f, .speed = 0.005f})
            .field(&ParticleEmitterComponent::size_variation, "size_variation", {.min = 0, .max = 1, .speed = 0.01f})
            .field(&ParticleEmitterComponent::color_start, "color_start")
            .field(&ParticleEmitterComponent::color_end, "color_end")
            .field(&ParticleEmitterComponent::color_over_life, "color_over_life", {.tooltip = "Colour and alpha over each particle's life (time 0..1, up to 8 keys); empty = Color Start to Color End"})
            .field(&ParticleEmitterComponent::size_over_life, "size_over_life", {.tooltip = "Size Start multiplier over each particle's life (time 0..1, up to 8 points); empty = Size Start to Size End", .hint = "curve"})
            .field(&ParticleEmitterComponent::speed_over_life, "speed_over_life", {.tooltip = "Movement speed multiplier over each particle's life (time 0..1, up to 8 points); empty = 1", .hint = "curve"})
            .field(&ParticleEmitterComponent::spin_over_life, "spin_over_life", {.tooltip = "Spin multiplier over each particle's life (time 0..1, up to 8 points); empty = 1", .hint = "curve"})
            .field(&ParticleEmitterComponent::intensity, "intensity", {.min = 0, .max = 1e3f, .speed = 0.05f, .tooltip = "> 1 glows through bloom"})
            .field(&ParticleEmitterComponent::spin_min, "spin_min", {.min = -1e4f, .max = 1e4f, .speed = 1, .hint = "degrees"})
            .field(&ParticleEmitterComponent::spin_max, "spin_max", {.min = -1e4f, .max = 1e4f, .speed = 1, .hint = "degrees"})
            .enumeration(&ParticleEmitterComponent::blend, "blend", {"alpha", "additive"})
            .field(&ParticleEmitterComponent::texture, "texture", {.tooltip = "Optional texture; empty = Builtin Texture", .hint = "texture"})
            .enumeration(&ParticleEmitterComponent::builtin_texture, "builtin_texture", {"soft_disc", "smoke", "flame"})
            .field(&ParticleEmitterComponent::softness, "softness", {.min = 0, .max = 100, .speed = 0.01f, .tooltip = "metres"})
            .field(&ParticleEmitterComponent::lit, "lit", {.tooltip = "Take sun, sun shadows and sky light (smoke, dust); off for glowing effects"})
            .field(&ParticleEmitterComponent::layer, "layer", {.min = -1000, .max = 1000, .tooltip = "2D sprite layer"})
            .field(&ParticleEmitterComponent::seed, "seed", {.tooltip = "0 = derived from the entity"})
            .field(&ParticleEmitterComponent::flipbook_columns, "flipbook_columns", {.min = 1, .max = 15, .tooltip = "Texture frame grid columns"})
            .field(&ParticleEmitterComponent::flipbook_rows, "flipbook_rows", {.min = 1, .max = 15, .tooltip = "Texture frame grid rows"})
            .field(&ParticleEmitterComponent::flipbook_frames, "flipbook_frames", {.min = 0, .max = 225, .tooltip = "Frames used; 0 = columns x rows"})
            .field(&ParticleEmitterComponent::flipbook_fps, "flipbook_fps", {.min = 0, .max = 240, .speed = 0.5f, .tooltip = "0 = frames span each particle's life"})
            .field(&ParticleEmitterComponent::flipbook_random_start, "flipbook_random_start")
            .field(&ParticleEmitterComponent::flipbook_blend, "flipbook_blend", {.tooltip = "Cross-fade between frames (smooth slow smoke and fire)"})
            .field(&ParticleEmitterComponent::velocity_stretch, "velocity_stretch", {.min = 0, .max = 10, .speed = 0.005f, .tooltip = "Seconds of motion added to the length; 0 = off"})
            .field(&ParticleEmitterComponent::trail_lifetime, "trail_lifetime", {.min = 0, .max = 60, .speed = 0.01f, .tooltip = "Seconds a trail point lives; 0 = no trails"})
            .field(&ParticleEmitterComponent::trail_min_distance, "trail_min_distance", {.min = 0, .max = 100, .speed = 0.005f, .tooltip = "Metres moved before a new trail point"})
            .field(&ParticleEmitterComponent::trail_max_points, "trail_max_points", {.min = 2, .max = 64, .tooltip = "Recorded points per particle"})
            .field(&ParticleEmitterComponent::trail_width, "trail_width", {.min = 0, .max = 100, .speed = 0.01f, .tooltip = "Head width x particle size"})
            .field(&ParticleEmitterComponent::trail_width_end, "trail_width_end", {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "Tail width as a fraction of the head"})
            .field(&ParticleEmitterComponent::trail_alpha_end, "trail_alpha_end", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Tail alpha as a fraction of the head"})
            .field(&ParticleEmitterComponent::trail_billboards, "trail_billboards", {.tooltip = "Also draw the particles"})
            .field(&ParticleEmitterComponent::mesh_primitive, "mesh_primitive", {.tooltip = "Mesh particles: cube|sphere|plane|cylinder; empty = billboards (CPU simulation only)"})
            .field(&ParticleEmitterComponent::mesh_asset, "mesh_asset", {.tooltip = "Mesh particles: model asset (overrides mesh_primitive)", .hint = "model"})
            .field(&ParticleEmitterComponent::mesh_index, "mesh_index", {.max = 4096, .tooltip = "Mesh within the model"})
            .field(&ParticleEmitterComponent::mesh_material, "mesh_material", {.tooltip = "Mesh particles: material asset; empty = the model's material or a default tinted by color_start", .hint = "material"})
            .field(&ParticleEmitterComponent::mesh_cast_shadows, "mesh_cast_shadows", {.tooltip = "Mesh particles cast sun and local-light shadows"})
            .field(&ParticleEmitterComponent::turbulence, "turbulence", {.min = 0, .max = 1000, .speed = 0.05f, .tooltip = "Swirling curl-noise acceleration (m/s^2); 0 = off"})
            .field(&ParticleEmitterComponent::turbulence_frequency, "turbulence_frequency", {.min = 0, .max = 100, .speed = 0.01f, .tooltip = "Swirls per metre"})
            .field(&ParticleEmitterComponent::turbulence_speed, "turbulence_speed", {.min = 0, .max = 100, .speed = 0.01f, .tooltip = "How fast the swirls change"})
            .field(&ParticleEmitterComponent::update_graph, "update_graph", {.tooltip = "Particle update graph (.vpfx) run on every particle each step: forces, velocity, size, colour and kill (CPU emitters)"})
            .field(&ParticleEmitterComponent::gpu, "gpu", {.tooltip = "Simulate on the GPU (3D): up to a million particles, depth collision, sorting and trails"})
            .field(&ParticleEmitterComponent::collision, "collision", {.tooltip = "Bounce off surfaces: GPU = what the camera sees (world space); CPU = the scene's physics colliders"})
            .field(&ParticleEmitterComponent::bounce, "bounce", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "0 = stop, 1 = elastic"})
            .field(&ParticleEmitterComponent::friction, "friction", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Tangential speed lost per contact"})
            .field(&ParticleEmitterComponent::collision_kill, "collision_kill", {.tooltip = "CPU: particles die on their first contact"})
            .field(&ParticleEmitterComponent::collision_life_loss, "collision_life_loss", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "CPU: fraction of lifetime lost per contact"})
            .field(&ParticleEmitterComponent::collision_thickness, "collision_thickness", {.min = 0.01f, .max = 100, .speed = 0.01f, .tooltip = "Metres behind a visible surface treated as solid"})
            .field(&ParticleEmitterComponent::sub_emitter, "sub_emitter", {.tooltip = "Emitter that bursts where this emitter's particles die, are born or hit a surface (CPU emitters)", .hint = "entity"})
            .enumeration(&ParticleEmitterComponent::sub_emitter_trigger, "sub_emitter_trigger", {"death", "birth", "collision", "event"})
            .field(&ParticleEmitterComponent::sub_emitter_count, "sub_emitter_count", {.min = 0, .max = 65536, .tooltip = "Particles per birth, death or contact"})
            .field(&ParticleEmitterComponent::sub_emitter_inherit_velocity, "sub_emitter_inherit_velocity", {.min = -10, .max = 10, .speed = 0.01f, .tooltip = "Fraction of the particle's velocity passed on"})
            .field(&ParticleEmitterComponent::cull_distance, "cull_distance", {.min = 0, .max = 1e5f, .speed = 0.5f, .tooltip = "Metres from the nearest camera beyond which the effect is removed and stops; 0 = never"})
            .field(&ParticleEmitterComponent::lod_distance, "lod_distance", {.min = 0, .max = 1e5f, .speed = 0.5f, .tooltip = "Metres beyond which the effect updates less often and spawns fewer particles; 0 = never"})
            .field(&ParticleEmitterComponent::lod_rate, "lod_rate", {.min = 0.1f, .max = 240, .speed = 0.5f, .tooltip = "Updates per second while throttled"})
            .field(&ParticleEmitterComponent::lod_spawn_scale, "lod_spawn_scale", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Fraction of the rate and bursts while throttled"})
            .enumeration(&ParticleEmitterComponent::offscreen, "offscreen", {"simulate", "throttle", "pause"})
            .commit();
        using FF = ParticleForceFieldComponent;
        scene::Schema<FF>("ParticleForceField", "Effects")
            .field(&FF::enabled, "enabled")
            .enumeration(&FF::kind, "kind", {"attract", "vortex", "wind"}, {.tooltip = "Attract pulls to the centre (negative strength pushes away); Vortex swirls around the entity's up axis; Wind pushes along it"})
            .field(&FF::strength, "strength", {.min = -1e4f, .max = 1e4f, .speed = 0.1f, .tooltip = "Acceleration in m/s^2 at the centre"})
            .field(&FF::radius, "radius", {.min = 0, .max = 1e4f, .speed = 0.05f, .tooltip = "Metres of influence; 0 = everywhere"})
            .field(&FF::falloff, "falloff", {.tooltip = "Fade to nothing at the radius"})
            .field(&FF::pull, "pull", {.min = -1e4f, .max = 1e4f, .speed = 0.1f, .tooltip = "Vortex: extra pull towards the axis (m/s^2)"})
            .enumeration(&FF::shape, "shape", {"sphere", "box"}, {.tooltip = "Sphere of radius, or a box of size that turns and scales with the entity"})
            .field(&FF::size, "size", {.min = 0, .max = 1e4f, .speed = 0.05f, .tooltip = "Box: edge lengths in metres before the entity's scale"})
            .commit();
    });
}

ParticleGraphLoader particle_graph_directory_loader(std::filesystem::path assets_root) {
    return [root = std::move(assets_root)](std::string_view path) -> Result<std::shared_ptr<const graph::ParticleProgram>> {
        auto clean = fs::sanitize_relative(path);
        if (!clean) return std::move(clean).error();
        auto text = fs::read_text(root / *clean, 4u * 1024u * 1024u);
        if (!text) return std::move(text).error();
        auto program = graph::compile_particle_graph_text(*text);
        if (!program) return make_error(program.error().code, std::format("{}: {}", *clean, program.error().message));
        return program;
    };
}

std::string ParticleSystem::graph_error(std::string_view path) const {
    const auto it = graphs_.find(std::string(path));
    return it == graphs_.end() ? std::string() : it->second.error;
}

ParticleSystem::ParticleSystem(ParticleSettings settings) : settings_(settings) { register_components(); }
ParticleSystem::~ParticleSystem() = default;

std::size_t ParticleSystem::sync(Scene& scene) {
    ecs::World& world = scene.world();
    std::vector<Entity> missing, orphans;
    world.each<ParticleEmitterComponent>([&](Entity e, ParticleEmitterComponent&) {
        const bool wanted = !filter_ || filter_(e);
        const bool has = world.has<EmitterState>(e);
        if (wanted && !has) missing.push_back(e);
        if (!wanted && has) orphans.push_back(e); // filtered out (ADR-0484): drop its particles
    });
    world.each_excluding<EmitterState>(ecs::World::Exclude<ParticleEmitterComponent>{}, [&](Entity e, EmitterState&) { orphans.push_back(e); });
    for (const Entity e : missing) world.add<EmitterState>(e);
    for (const Entity e : orphans) world.remove<EmitterState>(e);
    return missing.size() + orphans.size();
}

void ParticleSystem::update(Scene& scene, float dt) {
    ecs::World& world = scene.world();
    (void)sync(scene);

    work_.clear();
    world.each<ParticleEmitterComponent, EmitterState>([&](Entity e, ParticleEmitterComponent& c, EmitterState& s) {
        work_.push_back({e, &c, &s, scene.world_matrix(e), seed_of(scene.uuid(e), e), {}, false});
    });
    // ADR-2511: resolve update graphs serially (the loader and the cache are not thread-safe).
    std::uint32_t graph_failed = 0;
    for (Work& w : work_) {
        const std::string& path = w.emitter->update_graph;
        if (path.empty() || !settings_.update_graphs) {
            w.state->program.reset();
            continue;
        }
        auto it = graphs_.find(path);
        if (it == graphs_.end()) {
            LoadedGraph loaded;
            if (auto r = settings_.update_graphs(path)) loaded.program = std::move(*r);
            else loaded.error = r.error().message;
            it = graphs_.emplace(path, std::move(loaded)).first;
        }
        if (!it->second.program) ++graph_failed;
        w.state->program = it->second.program;
    }
    if (!explicit_viewers_) viewers_ = camera_viewers(scene, settings_.viewer_aspect);
    const std::span<const ParticleViewer> viewers(viewers_);
    fields_ = gather_force_fields(scene);
    const std::span<const ForceField> fields(fields_);
    // Simulation budget (ADR-0213): room for new CPU particles, nearest emitter first. Serial and
    // ordered by (distance, scene order), so the result does not depend on jobs.
    if (settings_.max_cpu_particles > 0) {
        std::vector<std::pair<float, std::size_t>> order;
        std::vector<std::uint32_t> survivors(work_.size(), 0);
        order.reserve(work_.size());
        const float step = std::isfinite(dt) ? std::max(0.0f, dt) : 0.0f;
        for (std::size_t i = 0; i < work_.size(); ++i) {
            work_[i].state->budget_room = std::numeric_limits<std::uint32_t>::max();
            if (simulated_on_gpu(*work_[i].emitter)) continue;
            float d2 = 0;
            if (!viewers.empty()) {
                const Vec3 p = work_[i].world.transform_point({0, 0, 0});
                d2 = std::numeric_limits<float>::max();
                for (const ParticleViewer& v : viewers) {
                    const Vec3 d = v.position - p;
                    d2 = std::min(d2, math::dot(d, d));
                }
            }
            order.emplace_back(d2, i);
            // Particles that outlive this frame's step keep their place (a throttled emitter's
            // longer step only frees more, so the count stays conservative).
            std::uint32_t n = 0;
            for (const Particle& p : work_[i].state->particles) n += p.age + step < p.life ? 1u : 0u;
            survivors[i] = n;
        }
        std::sort(order.begin(), order.end());
        std::uint64_t used = 0;
        for (const auto& o : order) used += survivors[o.second];
        // Live particles keep their place; the free room goes to the nearest emitters first.
        std::uint64_t free = used < settings_.max_cpu_particles ? settings_.max_cpu_particles - used : 0;
        for (const auto& o : order) {
            EmitterState& st = *work_[o.second].state;
            st.budget_room = static_cast<std::uint32_t>(std::min<std::uint64_t>(free, std::numeric_limits<std::uint32_t>::max()));
            // Reserve what the emitter needs to reach its steady state (rate x longest life plus its
            // burst, within max_particles); particles that die this step free room next update.
            const ParticleEmitterComponent& em = *work_[o.second].emitter;
            const double life = std::max(0.0f, std::max(em.lifetime_min, em.lifetime_max));
            const double rate = std::isfinite(em.rate) ? std::max(0.0f, em.rate) : 0.0;
            const double steady = std::ceil(rate * life) + em.burst + st.pending;
            const std::uint64_t need = static_cast<std::uint64_t>(std::min<double>(steady, std::min(em.max_particles, kHardCap)));
            const std::uint64_t alive = survivors[o.second];
            free -= std::min<std::uint64_t>(free, need > alive ? need - alive : 0);
        }
    } else {
        for (Work& w : work_) w.state->budget_room = std::numeric_limits<std::uint32_t>::max();
    }
    const auto run = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            Work& w = work_[i];
            EmitterState& st = *w.state;
            const ParticleEmitterComponent& em = *w.emitter;
            const Lod lod = choose_lod(em, st, w.world, viewers, st.viewer_distance);
            float step = dt;
            st.spawn_scale = 1;
            st.budget_denied = 0;
            if (lod == Lod::Culled) {
                // Out of range: drop the particles once and stay asleep (no spawning, no events).
                if (st.lod != Lod::Culled) clear_state(st);
                st.incoming.clear();
                st.lod = lod;
                continue;
            }
            if (lod == Lod::Paused) {
                st.lod = lod;
                st.lod_accumulator = 0;
                continue;
            }
            if (lod == Lod::Throttled) {
                st.spawn_scale = std::clamp(std::isfinite(em.lod_spawn_scale) ? em.lod_spawn_scale : 1.0f, 0.0f, 1.0f);
                st.lod_accumulator += std::max(0.0f, std::isfinite(dt) ? dt : 0.0f);
                const float interval = 1.0f / std::max(0.1f, std::isfinite(em.lod_rate) ? em.lod_rate : 15.0f);
                if (st.lod_accumulator + 1e-6f < interval) {
                    st.lod = lod;
                    w.skipped = true;
                    continue;
                }
                step = st.lod_accumulator;
                st.lod_accumulator = 0;
            } else if (st.lod_accumulator > 0) {
                step += st.lod_accumulator; // back to full rate: catch up the time not yet simulated
                st.lod_accumulator = 0;
            }
            st.lod = lod;
            const bool on_gpu = simulated_on_gpu(em);
            switch_path(st, on_gpu);
            if (!st.prewarmed) {
                st.prewarmed = true;
                // ADR-0346: a prewarmed looping emitter runs one cycle (or its longest life) in
                // 1/20 s steps before its first frame; nothing it does there reaches sub-emitters.
                if (em.prewarm && em.loop && em.emitting) {
                    const float life = std::max(0.001f, std::max(em.lifetime_min, em.lifetime_max));
                    const float span = std::min(60.0f, em.duration > 0 ? em.duration : life);
                    st.delay_elapsed = std::max(0.0f, em.start_delay);
                    const int steps = std::max(1, static_cast<int>(std::ceil(span * 20.0f)));
                    const float h = span / static_cast<float>(steps);
                    for (int k = 0; k < steps; ++k) {
                        if (on_gpu) (void)simulate_gpu(em, st, w.world, h, w.seed);
                        else (void)simulate(em, st, w.world, h, w.seed, &settings_.collider, fields);
                        st.events.clear();
                    }
                }
            }
            w.counts = on_gpu ? simulate_gpu(em, st, w.world, step, w.seed) : simulate(em, st, w.world, step, w.seed, &settings_.collider, fields);
            if (on_gpu) st.book.view.fields = em.force_fields ? fields : std::span<const ForceField>{};
        }
    };
    if (settings_.jobs && work_.size() >= std::max<std::uint32_t>(2, settings_.parallel_threshold)) settings_.jobs->parallel_for(0, work_.size(), 1, run);
    else run(0, work_.size());

    stats_ = {};
    stats_.emitters = static_cast<std::uint32_t>(work_.size());
    for (const Work& w : work_) {
        const auto alive = w.state->gpu ? static_cast<std::uint32_t>(w.state->book.live.size())
                                        : static_cast<std::uint32_t>(w.state->particles.size());
        stats_.alive += alive;
        if (w.state->gpu) {
            ++stats_.gpu_emitters;
            stats_.gpu_alive += alive;
        }
        stats_.spawned += w.counts.spawned;
        stats_.died += w.counts.died;
        stats_.collision_queries += w.counts.queries;
        stats_.collisions += w.counts.collisions;
        stats_.graph_particles += w.counts.graph;
        stats_.graph_spawned += w.counts.graph_spawned;
        switch (w.state->lod) {
        case Lod::Full: ++stats_.lod_full; break;
        case Lod::Throttled: ++stats_.lod_throttled; break;
        case Lod::Paused: ++stats_.lod_paused; break;
        case Lod::Culled: ++stats_.lod_culled; break;
        }
        stats_.lod_skipped += w.skipped ? 1u : 0u;
        if (!w.skipped && w.state->budget_denied > 0) {
            ++stats_.budget_limited;
            stats_.budget_denied += w.state->budget_denied;
        }
    }
    stats_.viewers = static_cast<std::uint32_t>(viewers_.size());
    stats_.force_fields = static_cast<std::uint32_t>(fields_.size());
    stats_.graph_failed = graph_failed;
    // Deliver sub-emitter events serially in work order, so the result does not depend on jobs.
    for (Work& w : work_) {
        std::vector<SubEvent>& events = w.state->events;
        if (events.empty()) continue;
        const Entity target = scene.find(w.emitter->sub_emitter);
        EmitterState* ts = target != w.entity && world.has<ParticleEmitterComponent>(target) ? world.get<EmitterState>(target) : nullptr;
        const auto n = static_cast<std::uint32_t>(events.size());
        if (ts == nullptr) {
            stats_.sub_emitter_dropped += n;
        } else {
            const std::size_t room = ts->incoming.size() < kMaxSubEmitterEvents ? kMaxSubEmitterEvents - ts->incoming.size() : 0;
            const std::size_t take = std::min<std::size_t>(room, events.size());
            ts->incoming.insert(ts->incoming.end(), events.begin(), events.begin() + static_cast<std::ptrdiff_t>(take));
            stats_.sub_emitter_events += static_cast<std::uint32_t>(take);
            stats_.sub_emitter_dropped += n - static_cast<std::uint32_t>(take);
        }
        events.clear();
    }
}

void ParticleSystem::set_viewers(std::span<const ParticleViewer> viewers) {
    viewers_.assign(viewers.begin(), viewers.end());
    explicit_viewers_ = true;
}

void ParticleSystem::use_scene_cameras() {
    viewers_.clear();
    explicit_viewers_ = false;
}

std::vector<ParticleViewer> camera_viewers(Scene& scene, float aspect) {
    std::vector<ParticleViewer> out;
    aspect = std::isfinite(aspect) && aspect > 0.01f ? aspect : 16.0f / 9.0f;
    scene.world().each<scene::CameraComponent>([&](Entity e, scene::CameraComponent& c) {
        if (!c.primary) return;
        Vec3 t, sc;
        math::Quat r;
        math::decompose(scene.world_matrix(e), t, r, sc);
        const Mat4 view = math::inverse(Mat4::trs(t, r, {1, 1, 1}));
        const float zn = std::max(1e-3f, c.z_near), zf = std::max(zn * 1.001f, c.z_far);
        Mat4 proj;
        if (c.projection == scene::CameraComponent::Projection::Orthographic) {
            const float h = 0.5f * std::max(1e-3f, c.ortho_height), w = h * aspect;
            proj = Mat4::orthographic(-w, w, -h, h, -zf, zf);
        } else {
            proj = Mat4::perspective(math::radians(std::clamp(c.fov_y_degrees, 1.0f, 179.0f)), aspect, zn, zf);
        }
        ParticleViewer v;
        v.position = t;
        v.frustum = math::Frustum::from_matrix(proj * view);
        v.has_frustum = true;
        out.push_back(v);
    });
    return out;
}

void add_particle_systems(gameplay::Simulation& sim, ParticleSystem& system) {
    ParticleSystem* sys = &system;
    sim.add_system("particles.sync", gameplay::Phase::PostUpdate, [sys](Scene& scene, const gameplay::FrameTime&) { (void)sys->sync(scene); });
    sim.add_system(
        "particles.update", gameplay::Phase::PostUpdate,
        [sys](Scene& scene, const gameplay::FrameTime& t) { sys->update(scene, static_cast<float>(t.dt)); },
        particle_update_options());
}

gameplay::SystemOptions particle_update_options() {
    gameplay::SystemOptions o;
    o.parallel = true;
    o.after = {"particles.sync"};
    o.reads = {"Transform", "Hierarchy", "Id", "ParticleEmitterComponent", "ParticleForceFieldComponent", "CameraComponent", "physics"};
    o.writes = {"EmitterState", "particles"};
    return o;
}

bool emit(Scene& scene, Entity e, std::uint32_t count) {
    ecs::World& world = scene.world();
    if (!world.has<ParticleEmitterComponent>(e)) return false;
    if (!world.has<EmitterState>(e)) world.add<EmitterState>(e);
    auto* s = world.get<EmitterState>(e);
    s->pending = std::min(kHardCap, s->pending + std::min(count, kHardCap));
    return true;
}

void clear_simulation(Scene& scene) {
    ecs::World& world = scene.world();
    std::vector<Entity> all;
    world.each<EmitterState>([&](Entity e, EmitterState&) { all.push_back(e); });
    for (const Entity e : all) world.remove<EmitterState>(e);
}

bool reset(Scene& scene, Entity e) {
    ecs::World& world = scene.world();
    if (!world.has<ParticleEmitterComponent>(e)) return false;
    if (auto* s = world.get<EmitterState>(e)) clear_state(*s);
    return true;
}

EmitterStatus status(Scene& scene, Entity e) {
    EmitterStatus out;
    ecs::World& world = scene.world();
    if (!world.has<ParticleEmitterComponent>(e)) return out;
    out.valid = true;
    if (const auto* s = world.get<EmitterState>(e)) {
        out.alive = s->gpu ? static_cast<std::uint32_t>(s->book.live.size()) : static_cast<std::uint32_t>(s->particles.size());
        out.emitted = s->emitted;
        out.time = s->time;
        out.finished = s->finished;
        out.lod = s->lod;
        out.viewer_distance = s->viewer_distance;
        out.budget_limited = s->budget_denied > 0;
    }
    return out;
}

void gather(Scene& scene, std::vector<EmitterView>& out) {
    scene.world().each<ParticleEmitterComponent, EmitterState>([&](Entity e, ParticleEmitterComponent& c, EmitterState& s) {
        if (s.gpu) {
            // Listed even when empty so a renderer sees resets and can drop its GPU particles.
            if (s.book.capacity == 0) return;
            EmitterView v{e, &c, {}, {}, s.bounds, {}, {}};
            v.gpu = &s.book.view;
            out.push_back(v);
            return;
        }
        if (s.billboards.empty() && s.ribbon_strips.empty() && s.mesh_transforms.empty() && s.lights.empty()) return;
        EmitterView v{e, &c, std::span<const Billboard>(s.billboards), std::span<const Vec3>(s.velocities), s.bounds,
                      std::span<const RibbonPoint>(s.ribbon_points), std::span<const std::uint32_t>(s.ribbon_strips)};
        if (!s.mesh_transforms.empty()) {
            v.billboards = {};
            v.velocities = {};
            v.mesh_transforms = s.mesh_transforms;
        }
        v.lights = s.lights;
        out.push_back(v);
    });
}

} // namespace gamut::particles
