// SPDX-License-Identifier: Apache-2.0
// Particle update graphs (ADR-2511).
//
// A `.vpfx` asset is a node graph (the shared document model with "domain": "particle") that
// runs once per live particle every simulation step, after the emitter's built-in forces: it
// reads the particle (position, velocity, age, life, a per-particle random number, its colour
// and size multipliers), the emitter (its position, the time, the step) and constants, combines
// them with math, vector, noise and comparison nodes, and its one Update node writes any of:
// an acceleration added to the velocity, a new velocity, a size multiplier, a colour multiplier
// and a kill flag. This is the Niagara / VFX Graph "particle update" stage in the engine's own
// graph editor, on the CPU.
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
};

// What it writes back; each `has_` flag says whether the Update node's input is linked (or set).
struct ParticleGraphOutput {
    bool has_acceleration{false}, has_velocity{false}, has_size{false}, has_color{false}, has_kill{false};
    math::Vec3 acceleration;
    math::Vec3 velocity;
    float size{1};
    math::Color color{1, 1, 1, 1};
    bool kill{false};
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
    [[nodiscard]] std::size_t instruction_count() const noexcept { return code_.size(); }
    [[nodiscard]] std::size_t register_count() const noexcept { return constants_.size(); }
    // Which Update outputs are written (the same for every particle).
    [[nodiscard]] const ParticleGraphOutput& writes() const noexcept { return writes_; }

private:
    friend class ParticleCompiler;
    std::vector<Instr> code_;
    std::vector<math::Vec4> constants_; // initial register values (literals; inputs are loaded by ops)
    ParticleGraphOutput writes_;
    std::array<std::uint16_t, 5> out_regs_{}; // acceleration, velocity, size, color, kill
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

// A small starter: particles swirl up around the emitter and fade out over their life.
[[nodiscard]] ScriptGraph starter_particle_graph();

} // namespace gamut::graph
