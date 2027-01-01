// SPDX-License-Identifier: Apache-2.0
// Particle update graphs (ADR-2511) with a spawn stage (ADR-2514).
//
// A `.vpfx` asset is a node graph (the shared document model with "domain": "particle") that
// runs once per live particle every simulation step, after the emitter's built-in forces: it
// reads the particle (position, velocity, age, life, a per-particle random number, its colour
// and size multipliers), the emitter (its position, the time, the step) and constants, combines
// them with math, vector, noise and comparison nodes, and its one Update node writes any of:
// an acceleration added to the velocity, a new velocity, a size multiplier, a colour multiplier
// a kill flag, four custom numbers kept on the particle and an event flag that fires the emitter's
// sub-emitter (ADR-2520). This is the Niagara / VFX Graph "particle update" stage in the engine's own
// graph editor, on the CPU. A Spawn node (ADR-2514) in the same graph runs once when each
// particle is born, after the emitter's shape, speed, lifetime and tint, and may set its starting
// position, velocity, life, size and colour: Niagara's "particle spawn" stage. A graph needs an
// Update node, a Spawn node or both; each stage runs only the nodes that feed its own output.
//
// - Data pins only (no exec): Number, Vector (xyz), Vec4 (a colour) and Bool. A Number output
//   may feed a Vector or Vec4 input (splat); every other link needs equal types. Unlinked inputs
//   use the literal on the node.
// - compile_particle_graph checks the graph and turns it into a ParticleProgram: a flat list of
//   instructions over four-float registers, one per node output, in dependency order, so running
//   it is a loop with no allocation. Programs are immutable and safe to share between threads.
// - Evaluation is deterministic: the same inputs give the same outputs on every platform that
//   implements IEEE float math (no threads, no random state; randomness comes from the
//   particle's own `random` input).
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/graph/graph.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::graph {

inline constexpr std::string_view kParticleGraphExtension = ".vpfx";
inline constexpr std::string_view kParticleUpdateNode = "pfx.update";
inline constexpr std::string_view kParticleSpawnNode = "pfx.spawn";
inline constexpr std::size_t kMaxParticleInstructions = 4096;

// Every particle node type, in palette order.
[[nodiscard]] std::span<const NodeDesc> particle_node_library();
[[nodiscard]] std::vector<GraphDiagnostic> validate_particle_graph(const ScriptGraph& graph);

// What a program reads for one particle.
struct ParticleGraphInput {
    math::Vec3 position;
    math::Vec3 velocity;
    float age{0};      // seconds
    float life{1};     // seconds
    float random{0};   // 0..1, fixed for the particle's life
    float size{1};     // the graph's size multiplier so far (1 at birth)
    math::Color color{1, 1, 1, 1}; // the graph's colour multiplier so far
    math::Vec3 emitter; // the emitter's position in the simulation space
    float time{0};     // seconds since the emitter started
    float dt{0};       // this step
    float index{0};    // birth order on the emitter (0, 1, 2, ...): rings, spirals, alternation
    math::Vec4 custom{}; // the particle's four custom numbers (ADR-2520); 0 until a stage writes them
};

// What it writes back; each `has_` flag says whether the Update node's input is linked (or set).
struct ParticleGraphOutput {
    bool has_acceleration{false}, has_velocity{false}, has_size{false}, has_color{false}, has_kill{false};
    bool has_custom{false}, has_event{false}; // ADR-2520
    math::Vec3 acceleration;
    math::Vec3 velocity;
    float size{1};
    math::Color color{1, 1, 1, 1};
    bool kill{false};
    math::Vec4 custom{}; // replaces the particle's custom numbers
    bool event{false};   // true this step; the emitter fires its sub-emitter when it turns true
};

// What the Spawn stage writes; each `has_` flag says whether the Spawn node's input is linked or set.
struct ParticleSpawnOutput {
    bool has_position{false}, has_velocity{false}, has_life{false}, has_size{false}, has_color{false};
    bool has_custom{false}; // ADR-2520
    math::Vec3 position;
    math::Vec3 velocity;
    float life{1};  // seconds, at least 0.001
    float size{1};  // starting size multiplier (>= 0)
    math::Color color{1, 1, 1, 1}; // starting colour multiplier
    math::Vec4 custom{};           // starting custom numbers
};

class ParticleProgram {
public:
    struct Instr {
        std::uint16_t op{0};
        std::uint16_t dst{0};
        std::array<std::uint16_t, 3> src{};
    };
    // Runs the program for one particle. `scratch` is resized to the register count on first use;
    // pass the same vector for every particle of an update to avoid allocations.
    void run(const ParticleGraphInput& in, ParticleGraphOutput& out, std::vector<math::Vec4>& scratch) const;
    // Runs the Spawn stage for one newborn particle (age 0, size and colour 1).
    void spawn(const ParticleGraphInput& in, ParticleSpawnOutput& out, std::vector<math::Vec4>& scratch) const;
    [[nodiscard]] bool has_update() const noexcept { return has_update_; }
    [[nodiscard]] bool has_spawn() const noexcept { return has_spawn_; }
    [[nodiscard]] std::size_t spawn_instruction_count() const noexcept { return spawn_code_.size(); }
    [[nodiscard]] std::size_t instruction_count() const noexcept { return code_.size(); }
    [[nodiscard]] std::size_t register_count() const noexcept { return constants_.size(); }
    // Which Update outputs are written (the same for every particle).
    [[nodiscard]] const ParticleGraphOutput& writes() const noexcept { return writes_; }
    [[nodiscard]] const ParticleSpawnOutput& spawn_writes() const noexcept { return spawn_writes_; }

private:
    friend class ParticleCompiler;
    std::vector<Instr> code_;
    std::vector<math::Vec4> constants_; // initial register values (literals; inputs are loaded by ops)
    ParticleGraphOutput writes_;
    std::array<std::uint16_t, 7> out_regs_{}; // acceleration, velocity, size, color, kill, custom, event
    std::vector<Instr> spawn_code_;
    ParticleSpawnOutput spawn_writes_;
    std::array<std::uint16_t, 6> spawn_regs_{}; // position, velocity, life, size, color, custom
    bool has_update_{false}, has_spawn_{false};
    void exec(const std::vector<Instr>& code, const ParticleGraphInput& in, std::vector<math::Vec4>& r) const;
};

struct ParticleGraphCompiled {
    std::shared_ptr<const ParticleProgram> program; // null when there are errors
    std::vector<GraphDiagnostic> diagnostics;
    [[nodiscard]] bool ok() const noexcept { return program != nullptr; }
    [[nodiscard]] std::string error_text() const;
};

[[nodiscard]] ParticleGraphCompiled compile_particle_graph(const ScriptGraph& graph);
// Parses `.vpfx` text and compiles it; errors name the first problem.
[[nodiscard]] Result<std::shared_ptr<const ParticleProgram>> compile_particle_graph_text(std::string_view text);

// A small starter: particles leave in a ring, swirl up around the emitter and fade out over their life.
[[nodiscard]] ScriptGraph starter_particle_graph();

} // namespace gamut::graph
