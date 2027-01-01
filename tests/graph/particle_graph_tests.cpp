// SPDX-License-Identifier: Apache-2.0
// Particle update graphs (ADR-2511) and spawn stages (ADR-2514): library, compiler, VM and the file format.
#include "gamut/graph/particle_graph.hpp"

#include "doctest.h"

#include <cmath>
#include <ostream>
#include <set>

using namespace gamut;
using graph::GraphDomain;
using graph::ParticleGraphInput;
using graph::ParticleGraphOutput;
using graph::ParticleSpawnOutput;
using graph::ScriptGraph;
using json::Value;
using math::Vec3;

namespace {

ScriptGraph particle_graph() {
    ScriptGraph g;
    g.domain = GraphDomain::Particle;
    return g;
}

ParticleGraphOutput run(const ScriptGraph& g, const ParticleGraphInput& in) {
    const auto c = graph::compile_particle_graph(g);
    REQUIRE_MESSAGE(c.ok(), c.error_text());
    std::vector<math::Vec4> scratch;
    ParticleGraphOutput out;
    c.program->run(in, out, scratch);
    return out;
}

std::string first_error(const ScriptGraph& g) {
    for (const auto& d : graph::validate_graph(g))
        if (d.severity == graph::GraphDiagnostic::Severity::Error) return d.message;
    return {};
}

} // namespace

TEST_CASE("pfx: every node type is unique, has a tooltip and is found through the shared library") {
    std::set<std::string> seen;
    for (const graph::NodeDesc& d : graph::particle_node_library()) {
        CHECK(seen.insert(d.type).second);
        CHECK(d.type.starts_with("pfx."));
        CHECK_FALSE(d.tooltip.empty());
        CHECK(graph::find_node_desc(d.type, GraphDomain::Particle) == &d);
        CHECK(graph::find_node_desc(d.type) == &d);
    }
    CHECK(seen.contains(std::string(graph::kParticleUpdateNode)));
    CHECK(graph::node_library(GraphDomain::Particle).size() == seen.size());
}

TEST_CASE("pfx: an unset Update node writes nothing; literals on the Update node are written") {
    ScriptGraph g = particle_graph();
    const std::uint32_t update = g.add_node(std::string(graph::kParticleUpdateNode));
    auto out = run(g, {});
    CHECK_FALSE(out.has_acceleration);
    CHECK_FALSE(out.has_velocity);
    CHECK_FALSE(out.has_size);
    CHECK_FALSE(out.has_color);
    CHECK_FALSE(out.has_kill);
    g.node(update)->inputs.set("acceleration", Value(json::Array{Value(0.0), Value(-9.8), Value(0.0)}));
    g.node(update)->inputs.set("kill", Value(true));
    out = run(g, {});
    CHECK(out.has_acceleration);
    CHECK(out.acceleration.y == doctest::Approx(-9.8f));
    CHECK(out.kill);
    CHECK_FALSE(out.has_size);
}

TEST_CASE("pfx: particle inputs flow through math into velocity, size, colour and kill") {
    ScriptGraph g = particle_graph();
    const std::uint32_t p = g.add_node("pfx.particle");
    const std::uint32_t update = g.add_node(std::string(graph::kParticleUpdateNode));
    // velocity = velocity x (1 + random)
    const std::uint32_t one_plus = g.add_node("pfx.add");
    g.node(one_plus)->inputs.set("a", Value(1.0));
    REQUIRE(g.connect(p, "random", one_plus, "b"));
    const std::uint32_t scale = g.add_node("pfx.vscale");
    REQUIRE(g.connect(p, "velocity", scale, "v"));
    REQUIRE(g.connect(one_plus, "result", scale, "s"));
    REQUIRE(g.connect(scale, "result", update, "velocity"));
    // size = 1 - progress (a Number feeding a Number)
    const std::uint32_t shrink = g.add_node("pfx.subtract");
    g.node(shrink)->inputs.set("a", Value(1.0));
    REQUIRE(g.connect(p, "progress", shrink, "b"));
    REQUIRE(g.connect(shrink, "result", update, "size"));
    // colour: white -> red over life
    const std::uint32_t tint = g.add_node("pfx.color_lerp");
    g.node(tint)->inputs.set("a", Value(json::Array{Value(1.0), Value(1.0), Value(1.0), Value(1.0)}));
    g.node(tint)->inputs.set("b", Value(json::Array{Value(1.0), Value(0.0), Value(0.0), Value(1.0)}));
    REQUIRE(g.connect(p, "progress", tint, "t"));
    REQUIRE(g.connect(tint, "result", update, "color"));
    // kill when below the floor
    const std::uint32_t split = g.add_node("pfx.split");
    REQUIRE(g.connect(p, "position", split, "v"));
    const std::uint32_t below = g.add_node("pfx.less");
    REQUIRE(g.connect(split, "y", below, "a"));
    REQUIRE(g.connect(below, "result", update, "kill"));

    ParticleGraphInput in;
    in.velocity = {1, 2, 3};
    in.random = 0.5f;
    in.age = 1.0f;
    in.life = 4.0f;
    in.position = {0, 2, 0};
    auto out = run(g, in);
    CHECK(out.has_velocity);
    CHECK(out.velocity.x == doctest::Approx(1.5f));
    CHECK(out.velocity.z == doctest::Approx(4.5f));
    CHECK(out.size == doctest::Approx(0.75f));
    CHECK(out.color.g == doctest::Approx(0.75f));
    CHECK(out.color.r == doctest::Approx(1.0f));
    CHECK_FALSE(out.kill);
    in.position.y = -0.5f;
    CHECK(run(g, in).kill);
}

TEST_CASE("pfx: vector, logic and noise nodes") {
    ScriptGraph g = particle_graph();
    const std::uint32_t p = g.add_node("pfx.particle");
    const std::uint32_t e = g.add_node("pfx.emitter");
    const std::uint32_t update = g.add_node(std::string(graph::kParticleUpdateNode));
    // acceleration = normalize(emitter - position) x 5 (pull towards the emitter) when farther than 2 m, else 0
    const std::uint32_t to = g.add_node("pfx.vsubtract");
    REQUIRE(g.connect(e, "position", to, "a"));
    REQUIRE(g.connect(p, "position", to, "b"));
    const std::uint32_t dir = g.add_node("pfx.normalize");
    REQUIRE(g.connect(to, "result", dir, "v"));
    const std::uint32_t pull = g.add_node("pfx.vscale");
    g.node(pull)->inputs.set("s", Value(5.0));
    REQUIRE(g.connect(dir, "result", pull, "v"));
    const std::uint32_t dist = g.add_node("pfx.length");
    REQUIRE(g.connect(to, "result", dist, "v"));
    const std::uint32_t far = g.add_node("pfx.greater");
    g.node(far)->inputs.set("b", Value(2.0));
    REQUIRE(g.connect(dist, "length", far, "a"));
    const std::uint32_t pick = g.add_node("pfx.vselect");
    REQUIRE(g.connect(far, "result", pick, "condition"));
    REQUIRE(g.connect(pull, "result", pick, "a"));
    REQUIRE(g.connect(pick, "result", update, "acceleration"));

    ParticleGraphInput in;
    in.position = {4, 0, 0};
    auto out = run(g, in);
    CHECK(out.acceleration.x == doctest::Approx(-5.0f));
    in.position = {1, 0, 0};
    out = run(g, in);
    CHECK(math::length(out.acceleration) == doctest::Approx(0.0f));

    // Curl noise is deterministic, bounded and (numerically) divergence-free; value noise is in 0..1.
    ScriptGraph n = particle_graph();
    const std::uint32_t np = n.add_node("pfx.particle");
    const std::uint32_t curl = n.add_node("pfx.curl_noise");
    const std::uint32_t nu = n.add_node(std::string(graph::kParticleUpdateNode));
    REQUIRE(n.connect(np, "position", curl, "position"));
    REQUIRE(n.connect(curl, "force", nu, "acceleration"));
    const std::uint32_t noise = n.add_node("pfx.noise");
    REQUIRE(n.connect(np, "position", noise, "position"));
    REQUIRE(n.connect(noise, "value", nu, "size"));
    const auto c = graph::compile_particle_graph(n);
    REQUIRE(c.ok());
    std::vector<math::Vec4> scratch;
    const auto field = [&](Vec3 at) {
        ParticleGraphInput i;
        i.position = at;
        i.time = 0.7f;
        ParticleGraphOutput o;
        c.program->run(i, o, scratch);
        return o;
    };
    for (int k = 0; k < 50; ++k) {
        const Vec3 at{static_cast<float>(k) * 0.37f, static_cast<float>(k % 7) * 0.5f, static_cast<float>(k % 5) * -0.8f};
        const auto o = field(at);
        CHECK(math::length(o.acceleration) <= 1.5f);
        CHECK(o.size >= 0.0f);
        CHECK(o.size <= 1.0f);
        const float h = 1e-2f;
        const float div = (field(at + Vec3{h, 0, 0}).acceleration.x - field(at - Vec3{h, 0, 0}).acceleration.x +
                           field(at + Vec3{0, h, 0}).acceleration.y - field(at - Vec3{0, h, 0}).acceleration.y +
                           field(at + Vec3{0, 0, h}).acceleration.z - field(at - Vec3{0, 0, h}).acceleration.z) /
                          (2 * h);
        CHECK(std::fabs(div) < 1e-2f);
        CHECK(field(at).acceleration.x == o.acceleration.x);
    }
}

TEST_CASE("pfx: the compiler diagnoses structure, types, literals and loops") {
    ScriptGraph g = particle_graph();
    CHECK(first_error(g).find("needs an Update node, a Spawn node") != std::string::npos);
    const std::uint32_t update = g.add_node(std::string(graph::kParticleUpdateNode));
    CHECK(first_error(g).empty());
    g.add_node(std::string(graph::kParticleUpdateNode));
    CHECK(first_error(g).find("only one Update node") != std::string::npos);
    g.nodes.pop_back();

    // A vector cannot feed a number; a number feeds a vector.
    const std::uint32_t p = g.add_node("pfx.particle");
    g.links.push_back({p, "velocity", update, "size"});
    CHECK(first_error(g).find("cannot feed") != std::string::npos);
    g.links.clear();
    CHECK(g.connect(p, "age", update, "acceleration"));
    CHECK(first_error(g).empty());
    CHECK_FALSE(g.connect(p, "velocity", update, "size"));

    const std::uint32_t add = g.add_node("pfx.add");
    g.node(add)->inputs.set("a", Value("text"));
    REQUIRE(g.connect(add, "result", update, "size"));
    CHECK(first_error(g).find("must be a finite") != std::string::npos);
    g.node(add)->inputs.set("a", Value(1.0));

    // a + (a + ...) loop
    const std::uint32_t add2 = g.add_node("pfx.add");
    REQUIRE(g.connect(add2, "result", add, "b"));
    g.links.push_back({add, "result", add2, "a"});
    CHECK(first_error(g).find("loop") != std::string::npos);

    ScriptGraph wrong;
    wrong.domain = GraphDomain::Procedural;
    CHECK_FALSE(graph::compile_particle_graph(wrong).ok());
    ScriptGraph unknown = particle_graph();
    unknown.add_node("pfx.nope");
    CHECK(first_error(unknown).find("unknown particle node") != std::string::npos);
}

TEST_CASE("pfx: particle graphs round-trip through .vpfx text and the starter graph fades and swirls") {
    const ScriptGraph starter = graph::starter_particle_graph();
    const std::string text = graph::serialize_graph(starter);
    CHECK(text.find("\"domain\": \"particle\"") != std::string::npos);
    auto parsed = graph::parse_graph(text);
    REQUIRE(parsed);
    CHECK(parsed->domain == GraphDomain::Particle);
    CHECK(graph::serialize_graph(*parsed) == text);
    auto program = graph::compile_particle_graph_text(text);
    REQUIRE_MESSAGE(program, (program ? "" : program.error().message));
    CHECK((*program)->instruction_count() > 0);
    ParticleGraphInput young, old;
    young.position = old.position = {0.3f, 1.0f, -0.2f};
    young.age = 0.1f;
    old.age = 0.95f;
    std::vector<math::Vec4> scratch;
    ParticleGraphOutput a, b;
    (*program)->run(young, a, scratch);
    (*program)->run(old, b, scratch);
    CHECK(a.has_acceleration);
    CHECK(math::length(a.acceleration) > 0.0f);
    CHECK(a.color.a == doctest::Approx(1.0f));
    CHECK(b.color.a < 0.1f);
    CHECK_FALSE(graph::compile_particle_graph_text("{ not json"));
    ScriptGraph pcg;
    pcg.domain = GraphDomain::Procedural;
    CHECK_FALSE(graph::compile_particle_graph_text(graph::serialize_graph(pcg)));
}

TEST_CASE("pfx: the Spawn stage writes a newborn's start values, separately from Update") {
    ScriptGraph g = particle_graph();
    const std::uint32_t spawn = g.add_node(std::string(graph::kParticleSpawnNode));
    // A Spawn-only graph is valid; Update does nothing.
    auto c = graph::compile_particle_graph(g);
    REQUIRE_MESSAGE(c.ok(), c.error_text());
    CHECK(c.program->has_spawn());
    CHECK_FALSE(c.program->has_update());
    g.add_node(std::string(graph::kParticleSpawnNode));
    CHECK(first_error(g).find("only one Spawn node") != std::string::npos);
    g.nodes.pop_back();

    // velocity = (index, 2, random seed 7) * 1; life = 3; size from a literal; colour unset.
    const std::uint32_t p = g.add_node("pfx.particle");
    const std::uint32_t rnd = g.add_node("pfx.random");
    g.node(rnd)->inputs.set("seed", Value(7.0));
    const std::uint32_t v = g.add_node("pfx.compose");
    g.node(v)->inputs.set("y", Value(2.0));
    REQUIRE(g.connect(p, "index", v, "x"));
    REQUIRE(g.connect(rnd, "value", v, "z"));
    REQUIRE(g.connect(v, "vector", spawn, "velocity"));
    g.node(spawn)->inputs.set("life", Value(3.0));
    g.node(spawn)->inputs.set("size", Value(-2.0)); // clamped to 0
    // An Update node whose input is fed by the same Particle node: each stage runs its own nodes.
    const std::uint32_t update = g.add_node(std::string(graph::kParticleUpdateNode));
    REQUIRE(g.connect(p, "velocity", update, "acceleration"));
    c = graph::compile_particle_graph(g);
    REQUIRE_MESSAGE(c.ok(), c.error_text());
    CHECK(c.program->has_update());
    CHECK(c.program->spawn_instruction_count() > 0);
    for (const auto& d : c.diagnostics) CHECK(d.severity != graph::GraphDiagnostic::Severity::Warning);

    std::vector<math::Vec4> scratch;
    ParticleGraphInput in;
    in.index = 4;
    in.random = 0.25f;
    ParticleSpawnOutput s;
    c.program->spawn(in, s, scratch);
    CHECK_FALSE(s.has_position);
    CHECK_FALSE(s.has_color);
    REQUIRE(s.has_velocity);
    CHECK(s.velocity.x == doctest::Approx(4.0f));
    CHECK(s.velocity.y == doctest::Approx(2.0f));
    CHECK(s.velocity.z >= 0.0f);
    CHECK(s.velocity.z < 1.0f);
    CHECK(s.has_life);
    CHECK(s.life == doctest::Approx(3.0f));
    CHECK(s.has_size);
    CHECK(s.size == 0.0f);
    const float z = s.velocity.z;
    // Random nodes are deterministic per particle, and differ between particles and seeds.
    c.program->spawn(in, s, scratch);
    CHECK(s.velocity.z == z);
    in.random = 0.75f;
    c.program->spawn(in, s, scratch);
    CHECK(s.velocity.z != z);

    ParticleGraphOutput u;
    in.velocity = {1, 0, 0};
    c.program->run(in, u, scratch);
    CHECK(u.has_acceleration);
    CHECK(u.acceleration.x == doctest::Approx(1.0f));
    CHECK_FALSE(u.has_velocity);

    // A node feeding neither stage still warns.
    g.add_node("pfx.sin");
    bool warned = false;
    for (const auto& d : graph::validate_graph(g))
        warned |= d.severity == graph::GraphDiagnostic::Severity::Warning && d.message.find("Update or Spawn") != std::string::npos;
    CHECK(warned);
}

TEST_CASE("pfx: the starter graph spawns particles along a golden-angle ring") {
    const auto c = graph::compile_particle_graph(graph::starter_particle_graph());
    REQUIRE_MESSAGE(c.ok(), c.error_text());
    REQUIRE(c.program->has_spawn());
    std::vector<math::Vec4> scratch;
    ParticleGraphInput a, b;
    a.index = 0;
    b.index = 1;
    ParticleSpawnOutput sa, sb;
    c.program->spawn(a, sa, scratch);
    c.program->spawn(b, sb, scratch);
    REQUIRE(sa.has_velocity);
    CHECK(sa.velocity.y > 0.0f);
    CHECK(math::length(sa.velocity - sb.velocity) > 0.5f);
}

TEST_CASE("pfx: custom numbers are set at spawn, read and rewritten by Update, and the event flag is written (ADR-2520)") {
    ScriptGraph g = particle_graph();
    const std::uint32_t spawn = g.add_node(std::string(graph::kParticleSpawnNode));
    g.node(spawn)->inputs.set("custom", Value(json::Array{Value(1.0), Value(2.0), Value(3.0), Value(4.0)}));
    const std::uint32_t p = g.add_node("pfx.particle");
    const std::uint32_t split = g.add_node("pfx.split4");
    REQUIRE(g.connect(p, "custom", split, "v"));
    const std::uint32_t timer = g.add_node("pfx.add");
    REQUIRE(g.connect(split, "x", timer, "a"));
    g.node(timer)->inputs.set("b", Value(0.5));
    const std::uint32_t xyz = g.add_node("pfx.compose");
    REQUIRE(g.connect(timer, "result", xyz, "x"));
    REQUIRE(g.connect(split, "w", xyz, "y"));
    const std::uint32_t pack = g.add_node("pfx.compose4");
    REQUIRE(g.connect(xyz, "vector", pack, "xyz"));
    g.node(pack)->inputs.set("w", Value(9.0));
    const std::uint32_t over = g.add_node("pfx.greater");
    REQUIRE(g.connect(timer, "result", over, "a"));
    g.node(over)->inputs.set("b", Value(1.0));
    const std::uint32_t update = g.add_node(std::string(graph::kParticleUpdateNode));
    REQUIRE(g.connect(pack, "vec4", update, "custom"));
    REQUIRE(g.connect(over, "result", update, "event"));

    const auto c = graph::compile_particle_graph(g);
    REQUIRE_MESSAGE(c.ok(), c.error_text());
    std::vector<math::Vec4> scratch;
    ParticleSpawnOutput start;
    c.program->spawn({}, start, scratch);
    REQUIRE(start.has_custom);
    CHECK(start.custom.w == doctest::Approx(4.0f));
    CHECK(c.program->writes().has_custom);
    CHECK(c.program->writes().has_event);

    ParticleGraphInput in;
    in.custom = start.custom; // (1, 2, 3, 4)
    ParticleGraphOutput out;
    c.program->run(in, out, scratch);
    CHECK(out.custom.x == doctest::Approx(1.5f));
    CHECK(out.custom.y == doctest::Approx(4.0f)); // w moved into y
    CHECK(out.custom.z == doctest::Approx(0.0f));
    CHECK(out.custom.w == doctest::Approx(9.0f));
    CHECK(out.event); // 1.5 > 1
    in.custom = {};
    c.program->run(in, out, scratch);
    CHECK(out.custom.x == doctest::Approx(0.5f));
    CHECK_FALSE(out.event);

    // A graph without custom or event leaves them unwritten.
    ScriptGraph plain = particle_graph();
    plain.add_node(std::string(graph::kParticleUpdateNode));
    const auto none = run(plain, {});
    CHECK_FALSE(none.has_custom);
    CHECK_FALSE(none.has_event);
}
