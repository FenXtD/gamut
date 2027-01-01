// SPDX-License-Identifier: Apache-2.0
// Particle update graphs (ADR-2511) and their spawn stage (ADR-2514): library, compiler and the register VM.
#include "gamut/graph/particle_graph.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>

namespace gamut::graph {

using math::Vec3;
using math::Vec4;
using json::Value;

namespace {

using T = PinType;

enum Op : std::uint16_t {
    kPosition, kVelocity, kAge, kLife, kProgress, kRandom, kSize, kColor, kEmitter, kTime, kDt, kIndex, kHash,
    kAdd, kSub, kMul, kDiv, kMin, kMax, kLerp, kClamp, kSmoothstep, kSin, kCos, kAbs,
    kLength, kNormalize, kDot, kCross, kCompose, kSplitX, kSplitY, kSplitZ,
    kCurl, kNoise, kGreater, kLess, kAnd, kOr, kNot, kSelect,
    kCustom, kSplitW, kCompose4, // ADR-2520
};

PinDesc pin(std::string name, PinType type, Value def = {}) { return {std::move(name), type, std::move(def), {}}; }
Value vec(double x, double y, double z) { return Value(json::Array{Value(x), Value(y), Value(z)}); }
Value col(double r, double g, double b, double a) { return Value(json::Array{Value(r), Value(g), Value(b), Value(a)}); }

// One instruction per output (in output order); each instruction reads the node's inputs in order.
struct NodeOps {
    std::vector<Op> ops;
};

struct Library {
    std::vector<NodeDesc> nodes;
    std::unordered_map<std::string, NodeOps> ops;
};

Library build() {
    Library L;
    auto node = [&](std::string type, std::string category, std::string title, std::vector<PinDesc> ins, std::vector<PinDesc> outs,
                    std::vector<Op> ops, std::string tip) {
        L.ops[type] = NodeOps{std::move(ops)};
        L.nodes.push_back({std::move(type), std::move(category), std::move(title), std::move(tip), NodeKind::Pure, std::move(ins),
                           std::move(outs), {}, {}, {}});
    };
    const auto num = [](std::string n, double d = 0.0) { return pin(std::move(n), T::Number, Value(d)); };
    const auto v3 = [](std::string n, double x = 0, double y = 0, double z = 0) { return pin(std::move(n), T::Vector, vec(x, y, z)); };
    const auto c4 = [](std::string n, double r = 1, double g = 1, double b = 1, double a = 1) {
        return pin(std::move(n), T::Vec4, col(r, g, b, a));
    };
    const auto boolean = [](std::string n, bool d = false) { return pin(std::move(n), T::Bool, Value(d)); };

    node(std::string(kParticleUpdateNode), "Output", "Update",
         {pin("acceleration", T::Vector), pin("velocity", T::Vector), pin("size", T::Number), pin("color", T::Vec4),
          pin("kill", T::Bool), pin("custom", T::Vec4), pin("event", T::Bool)},
         {}, {},
         "What the graph does to each particle every step. acceleration (m/s^2) is added to the velocity; velocity replaces "
         "it; size and color multiply the emitter's own size and colour; kill removes the particle; custom replaces the "
         "particle's four custom numbers (ADR-2520); event fires the emitter's sub-emitter (trigger: event) at the particle "
         "on each step it turns true. Unlinked, unset inputs leave the particle alone.");

    node(std::string(kParticleSpawnNode), "Output", "Spawn",
         {pin("position", T::Vector), pin("velocity", T::Vector), pin("life", T::Number), pin("size", T::Number),
          pin("color", T::Vec4), pin("custom", T::Vec4)},
         {}, {},
         "What the graph does to each particle once, when it is born, after the emitter's shape, speed, lifetime and tint "
         "(ADR-2514). position and velocity replace the emitter's (simulation space); life replaces the lifetime in seconds; "
         "size and color set the starting multipliers the Update stage reads and drawing applies; custom sets the particle's "
         "four custom numbers (0 otherwise). Unlinked, unset inputs keep the emitter's values.");

    // Inputs.
    node("pfx.particle", "Input", "Particle", {},
         {pin("position", T::Vector), pin("velocity", T::Vector), pin("age", T::Number), pin("life", T::Number),
          pin("progress", T::Number), pin("random", T::Number), pin("size", T::Number), pin("color", T::Vec4),
          pin("index", T::Number), pin("custom", T::Vec4)},
         {kPosition, kVelocity, kAge, kLife, kProgress, kRandom, kSize, kColor, kIndex, kCustom},
         "The particle: position and velocity in the emitter's simulation space, age and life in seconds, "
         "progress = age / life (0..1), a random number fixed for its life, the size and colour multipliers the graph set "
         "(1 at birth) and its birth order on the emitter (index: 0, 1, 2, ...). In the Spawn stage age is 0 and the rest "
         "are what the emitter gave the newborn particle. custom holds the four numbers the graph stored on the particle "
         "(ADR-2520): a phase, a target height, a generation, a timer.");
    node("pfx.random", "Input", "Random", {num("seed")}, {pin("value", T::Number)}, {kHash},
         "Another random number in 0..1, fixed for the particle's life: each seed gives an independent one (for a random "
         "direction, use three seeds).");
    node("pfx.emitter", "Input", "Emitter", {}, {pin("position", T::Vector), pin("time", T::Number), pin("dt", T::Number)},
         {kEmitter, kTime, kDt}, "The emitter's position (in the simulation space), seconds since it started and this step.");
    node("pfx.number", "Input", "Number", {num("value")}, {pin("value", T::Number)}, {kAdd}, "A constant number.");
    node("pfx.vector", "Input", "Vector", {v3("value")}, {pin("value", T::Vector)}, {kAdd}, "A constant vector.");
    node("pfx.color", "Input", "Color", {c4("value")}, {pin("value", T::Vec4)}, {kAdd}, "A constant colour (RGBA).");

    // Number math.
    const auto binary = [&](std::string type, std::string title, Op op, std::string tip, double a = 0, double b = 0) {
        node(std::move(type), "Math", std::move(title), {num("a", a), num("b", b)}, {pin("result", T::Number)}, {op}, std::move(tip));
    };
    binary("pfx.add", "Add", kAdd, "a + b");
    binary("pfx.subtract", "Subtract", kSub, "a - b");
    binary("pfx.multiply", "Multiply", kMul, "a x b", 1, 1);
    binary("pfx.divide", "Divide", kDiv, "a / b (0 when b is 0)", 1, 1);
    binary("pfx.min", "Min", kMin, "The smaller of a and b");
    binary("pfx.max", "Max", kMax, "The larger of a and b");
    node("pfx.lerp", "Math", "Lerp", {num("a"), num("b", 1), num("t", 0.5)}, {pin("result", T::Number)}, {kLerp},
         "a + (b - a) x t");
    node("pfx.clamp", "Math", "Clamp", {num("value"), num("min"), num("max", 1)}, {pin("result", T::Number)}, {kClamp},
         "value kept between min and max");
    node("pfx.smoothstep", "Math", "Smoothstep", {num("edge0"), num("edge1", 1), num("x")}, {pin("result", T::Number)},
         {kSmoothstep}, "0 below edge0, 1 above edge1, a smooth S-curve between: fades in and out over a particle's life");
    node("pfx.sin", "Math", "Sin", {num("x")}, {pin("result", T::Number)}, {kSin}, "sin(x), x in radians");
    node("pfx.cos", "Math", "Cos", {num("x")}, {pin("result", T::Number)}, {kCos}, "cos(x), x in radians");
    node("pfx.abs", "Math", "Abs", {num("x")}, {pin("result", T::Number)}, {kAbs}, "|x|");

    // Vectors.
    node("pfx.vadd", "Vector", "Vector Add", {v3("a"), v3("b")}, {pin("result", T::Vector)}, {kAdd}, "a + b");
    node("pfx.vsubtract", "Vector", "Vector Subtract", {v3("a"), v3("b")}, {pin("result", T::Vector)}, {kSub}, "a - b");
    node("pfx.vscale", "Vector", "Scale", {v3("v", 1, 1, 1), num("s", 1)}, {pin("result", T::Vector)}, {kMul}, "v x s");
    node("pfx.vlerp", "Vector", "Vector Lerp", {v3("a"), v3("b", 1, 1, 1), num("t", 0.5)}, {pin("result", T::Vector)}, {kLerp},
         "a + (b - a) x t");
    node("pfx.length", "Vector", "Length", {v3("v")}, {pin("length", T::Number)}, {kLength}, "The length of v");
    node("pfx.normalize", "Vector", "Normalize", {v3("v", 0, 1, 0)}, {pin("result", T::Vector)}, {kNormalize},
         "v scaled to length 1 (zero stays zero)");
    node("pfx.dot", "Vector", "Dot", {v3("a"), v3("b")}, {pin("result", T::Number)}, {kDot}, "a . b");
    node("pfx.cross", "Vector", "Cross", {v3("a"), v3("b")}, {pin("result", T::Vector)}, {kCross}, "a x b");
    node("pfx.compose", "Vector", "Make Vector", {num("x"), num("y"), num("z")}, {pin("vector", T::Vector)}, {kCompose},
         "(x, y, z)");
    node("pfx.split", "Vector", "Split Vector", {v3("v")}, {pin("x", T::Number), pin("y", T::Number), pin("z", T::Number)},
         {kSplitX, kSplitY, kSplitZ}, "The components of v");
    node("pfx.split4", "Vector", "Split Vec4", {c4("v", 0, 0, 0, 0)},
         {pin("x", T::Number), pin("y", T::Number), pin("z", T::Number), pin("w", T::Number)}, {kSplitX, kSplitY, kSplitZ, kSplitW},
         "The four components of a colour or of the particle's custom numbers");
    node("pfx.compose4", "Vector", "Make Vec4", {v3("xyz"), num("w")}, {pin("vec4", T::Vec4)}, {kCompose4},
         "(x, y, z, w) from a vector and a number: build the custom numbers or a colour");

    // Colour.
    node("pfx.color_lerp", "Color", "Color Lerp", {c4("a"), c4("b", 1, 1, 1, 0), num("t", 0.5)}, {pin("result", T::Vec4)},
         {kLerp}, "a + (b - a) x t, per channel");
    node("pfx.color_multiply", "Color", "Color Multiply", {c4("a"), c4("b")}, {pin("result", T::Vec4)}, {kMul},
         "a x b, per channel");

    // Noise.
    node("pfx.curl_noise", "Noise", "Curl Noise", {v3("position"), num("frequency", 0.5), num("speed", 1)},
         {pin("force", T::Vector)}, {kCurl},
         "A swirling, divergence-free direction field (about unit strength) at position: frequency = swirls per metre, "
         "speed = how fast it changes over the emitter's time. Scale it and feed acceleration.");
    node("pfx.noise", "Noise", "Noise", {v3("position"), num("frequency", 1)}, {pin("value", T::Number)}, {kNoise},
         "Smooth 3D value noise in 0..1 at position (frequency = features per metre)");

    // Logic.
    node("pfx.greater", "Logic", "Greater", {num("a"), num("b")}, {pin("result", T::Bool)}, {kGreater}, "a > b");
    node("pfx.less", "Logic", "Less", {num("a"), num("b")}, {pin("result", T::Bool)}, {kLess}, "a < b");
    node("pfx.and", "Logic", "And", {boolean("a"), boolean("b")}, {pin("result", T::Bool)}, {kAnd}, "a and b");
    node("pfx.or", "Logic", "Or", {boolean("a"), boolean("b")}, {pin("result", T::Bool)}, {kOr}, "a or b");
    node("pfx.not", "Logic", "Not", {boolean("a")}, {pin("result", T::Bool)}, {kNot}, "not a");
    node("pfx.select", "Logic", "Select", {boolean("condition"), num("a"), num("b")}, {pin("result", T::Number)}, {kSelect},
         "a when condition, else b");
    node("pfx.vselect", "Logic", "Select Vector", {boolean("condition"), v3("a"), v3("b")}, {pin("result", T::Vector)},
         {kSelect}, "a when condition, else b");
    return L;
}

const Library& lib() {
    static const Library l = build();
    return l;
}

const NodeDesc* find(std::string_view type) {
    static const auto index = [] {
        std::unordered_map<std::string_view, const NodeDesc*> idx;
        for (const NodeDesc& d : lib().nodes) idx.emplace(d.type, &d);
        return idx;
    }();
    const auto it = index.find(type);
    return it == index.end() ? nullptr : it->second;
}

bool compatible(PinType from, PinType to) {
    return from == to || (from == T::Number && (to == T::Vector || to == T::Vec4));
}

Vec4 splat(float v) { return {v, v, v, v}; }

// A literal as a register value: numbers and bools splat, vectors pad w with 0.
bool literal_value(const Value& v, PinType type, Vec4& out) {
    switch (type) {
    case T::Number:
        if (!v.is_number() || !std::isfinite(v.as_number())) return false;
        out = splat(v.as_float());
        return true;
    case T::Bool:
        if (!v.is_bool()) return false;
        out = splat(v.as_bool() ? 1.0f : 0.0f);
        return true;
    case T::Vector:
    case T::Vec4: {
        const std::size_t n = type == T::Vector ? 3 : 4;
        if (!v.is_array() || v.size() < n) return false;
        float c[4] = {0, 0, 0, 0};
        for (std::size_t i = 0; i < n; ++i) {
            if (!v[i].is_number() || !std::isfinite(v[i].as_number())) return false;
            c[i] = v[i].as_float();
        }
        out = {c[0], c[1], c[2], c[3]};
        return true;
    }
    default: return false;
    }
}

std::uint32_t hash3(std::int32_t x, std::int32_t y, std::int32_t z) noexcept {
    auto h = static_cast<std::uint32_t>(x) * 0x8da6b343u ^ static_cast<std::uint32_t>(y) * 0xd8163841u ^
             static_cast<std::uint32_t>(z) * 0xcb1ab31fu;
    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    h *= 0x297a2d39u;
    h ^= h >> 15;
    return h;
}

float value_noise(Vec3 p) noexcept {
    const float fx = std::floor(p.x), fy = std::floor(p.y), fz = std::floor(p.z);
    if (!std::isfinite(fx) || !std::isfinite(fy) || !std::isfinite(fz) || std::fabs(fx) > 1e9f || std::fabs(fy) > 1e9f ||
        std::fabs(fz) > 1e9f)
        return 0.5f;
    const auto ix = static_cast<std::int32_t>(fx), iy = static_cast<std::int32_t>(fy), iz = static_cast<std::int32_t>(fz);
    const auto s = [](float t) { return t * t * (3.0f - 2.0f * t); };
    const float tx = s(p.x - fx), ty = s(p.y - fy), tz = s(p.z - fz);
    const auto corner = [&](int dx, int dy, int dz) {
        return static_cast<float>(hash3(ix + dx, iy + dy, iz + dz) >> 8) * (1.0f / 16777216.0f);
    };
    const auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
    const float x00 = lerp(corner(0, 0, 0), corner(1, 0, 0), tx), x10 = lerp(corner(0, 1, 0), corner(1, 1, 0), tx);
    const float x01 = lerp(corner(0, 0, 1), corner(1, 0, 1), tx), x11 = lerp(corner(0, 1, 1), corner(1, 1, 1), tx);
    return lerp(lerp(x00, x10, ty), lerp(x01, x11, ty), tz);
}

// The curl of two sine potentials at different, rotated frequencies; divergence-free by
// construction, about unit magnitude.
Vec3 curl_noise(Vec3 p, float frequency, float phase) noexcept {
    const float k = 2.0f * math::kPi * frequency;
    const Vec3 a{std::cos(k * p.y + 2.3f * phase), std::cos(k * p.z + phase), std::cos(k * p.x + 1.7f * phase)};
    const float k2 = k * 1.618f;
    const Vec3 b{-std::cos(k2 * p.z + 0.9f * phase), -std::cos(k2 * p.x + 2.9f * phase), -std::cos(k2 * p.y + 1.3f * phase)};
    return (a + b * 0.5f) * (1.0f / 1.5f);
}

Vec3 xyz(const Vec4& v) { return {v.x, v.y, v.z}; }
Vec4 v4(Vec3 v, float w = 0) { return {v.x, v.y, v.z, w}; }

} // namespace

// ---- compiler ----

class ParticleCompiler {
public:
    explicit ParticleCompiler(const ScriptGraph& g) : g_(g) {}

    ParticleGraphCompiled run() {
        ParticleGraphCompiled out;
        auto program = std::make_shared<ParticleProgram>();
        program_ = program.get();
        check();
        if (!has_errors()) emit();
        out.diagnostics = std::move(diags_);
        if (!std::any_of(out.diagnostics.begin(), out.diagnostics.end(),
                         [](const GraphDiagnostic& d) { return d.severity == GraphDiagnostic::Severity::Error; }))
            out.program = std::move(program);
        return out;
    }

private:
    void error(std::uint32_t node, std::string pin_name, std::string message) {
        diags_.push_back({GraphDiagnostic::Severity::Error, node, std::move(pin_name), std::move(message)});
    }
    void warning(std::uint32_t node, std::string message) {
        diags_.push_back({GraphDiagnostic::Severity::Warning, node, {}, std::move(message)});
    }
    [[nodiscard]] bool has_errors() const {
        return std::any_of(diags_.begin(), diags_.end(), [](const GraphDiagnostic& d) { return d.severity == GraphDiagnostic::Severity::Error; });
    }
    static const PinDesc* find_pin(const std::vector<PinDesc>& pins, std::string_view name, std::size_t* index = nullptr) {
        for (std::size_t i = 0; i < pins.size(); ++i)
            if (pins[i].name == name) {
                if (index) *index = i;
                return &pins[i];
            }
        return nullptr;
    }

    void check() {
        if (g_.domain != GraphDomain::Particle) {
            error(0, {}, "this is not a particle graph");
            return;
        }
        for (const GraphNode& n : g_.nodes) {
            const NodeDesc* d = find(n.type);
            if (!d) {
                error(n.id, {}, std::format("unknown particle node type '{}'", n.type));
                continue;
            }
            desc_[n.id] = d;
            if (n.type == kParticleUpdateNode) updates_.push_back(n.id);
            if (n.type == kParticleSpawnNode) spawns_.push_back(n.id);
        }
        for (const GraphLink& l : g_.links) check_link(l);
        if (updates_.empty() && spawns_.empty()) error(0, {}, "the graph needs an Update node, a Spawn node or both");
        for (std::size_t i = 1; i < updates_.size(); ++i) error(updates_[i], {}, "only one Update node is allowed");
        for (std::size_t i = 1; i < spawns_.size(); ++i) error(spawns_[i], {}, "only one Spawn node is allowed");
        for (const GraphNode& n : g_.nodes) {
            const auto it = desc_.find(n.id);
            if (it == desc_.end()) continue;
            for (const PinDesc& p : it->second->inputs) {
                if (links_.contains({n.id, p.name})) continue;
                const Value* v = n.inputs.find(p.name);
                Vec4 tmp;
                if (v && !literal_value(*v, p.type, tmp))
                    error(n.id, p.name, std::format("'{}' must be a finite {}", p.name, pin_type_name(p.type)));
            }
        }
        if (has_errors()) return;
        if (!updates_.empty()) update_order_ = order_from(updates_.front());
        if (!spawns_.empty() && !has_errors()) spawn_order_ = order_from(spawns_.front());
        for (const GraphNode& n : g_.nodes)
            if (!placed_.contains(n.id) && !has_errors()) warning(n.id, "not connected to the Update or Spawn node; it does nothing");
    }

    void check_link(const GraphLink& l) {
        const GraphNode* from = g_.node(l.from_node);
        const GraphNode* to = g_.node(l.to_node);
        if (!from || !to) {
            error(from ? l.to_node : l.from_node, {}, "a link points at a node that does not exist");
            return;
        }
        const NodeDesc* fd = find(from->type);
        const NodeDesc* td = find(to->type);
        if (!fd || !td) return;
        const PinDesc* o = find_pin(fd->outputs, l.from_pin);
        const PinDesc* i = find_pin(td->inputs, l.to_pin);
        if (!o) {
            error(l.from_node, l.from_pin, std::format("{} has no output '{}'", fd->title, l.from_pin));
            return;
        }
        if (!i) {
            error(l.to_node, l.to_pin, std::format("{} has no input '{}'", td->title, l.to_pin));
            return;
        }
        if (!compatible(o->type, i->type)) {
            error(l.to_node, l.to_pin,
                  std::format("a {} output cannot feed a {} input", pin_type_name(o->type), pin_type_name(i->type)));
            return;
        }
        const std::pair<std::uint32_t, std::string> key{l.to_node, l.to_pin};
        if (links_.contains(key)) error(l.to_node, l.to_pin, "this input has more than one link");
        links_[key] = &l;
    }

    // Post-order from an output node (iterative; a node on the stack reached again is a loop).
    std::vector<std::uint32_t> order_from(std::uint32_t root) {
        std::vector<std::uint32_t> order;
        std::map<std::uint32_t, int> state;
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root, 0}};
        state[root] = 1;
        while (!stack.empty()) {
            auto& [id, next] = stack.back();
            const NodeDesc& d = *desc_.at(id);
            if (next == d.inputs.size()) {
                state[id] = 2;
                order.push_back(id);
                placed_.insert(id);
                stack.pop_back();
                continue;
            }
            const auto it = links_.find({id, d.inputs[next++].name});
            if (it == links_.end()) continue;
            const std::uint32_t up = it->second->from_node;
            if (state[up] == 1) {
                error(up, {}, "this node feeds itself through a loop of links");
                return order;
            }
            if (state[up] == 0) {
                state[up] = 1;
                stack.emplace_back(up, 0);
            }
        }
        return order;
    }

    std::uint16_t new_register(Vec4 initial = {}) {
        program_->constants_.push_back(initial);
        return static_cast<std::uint16_t>(program_->constants_.size() - 1);
    }

    // The register holding input `p` of node `n`: the linked output, else a literal constant.
    std::uint16_t input_register(const GraphNode& n, const PinDesc& p) {
        if (const auto it = links_.find({n.id, p.name}); it != links_.end()) {
            const GraphLink& l = *it->second;
            return outputs_.at({l.from_node, l.from_pin});
        }
        Vec4 v;
        const Value* lit = n.inputs.find(p.name);
        if (!(lit && literal_value(*lit, p.type, v))) (void)literal_value(p.default_value, p.type, v);
        return new_register(v);
    }

    void emit() {
        ParticleProgram& P = *program_;
        new_register(); // register 0: zero, the target of unset outputs
        P.has_update_ = !updates_.empty();
        P.has_spawn_ = !spawns_.empty();
        emit_stage(update_order_, P.code_, false);
        outputs_.clear(); // registers reset per run: the spawn stage computes its own values
        emit_stage(spawn_order_, P.spawn_code_, true);
        const std::size_t total = P.code_.size() + P.spawn_code_.size();
        if (total > kMaxParticleInstructions)
            error(0, {}, std::format("the graph makes {} instructions; the limit is {}", total, kMaxParticleInstructions));
        if (P.constants_.size() > 65535) error(0, {}, "the graph is too large");
    }

    void emit_stage(const std::vector<std::uint32_t>& order, std::vector<ParticleProgram::Instr>& code, bool spawn) {
        ParticleProgram& P = *program_;
        for (std::uint32_t id : order) {
            const GraphNode& n = *g_.node(id);
            const NodeDesc& d = *desc_.at(id);
            if (n.type == kParticleUpdateNode || n.type == kParticleSpawnNode) {
                bool* has[7]{};
                if (spawn) {
                    ParticleSpawnOutput& w = P.spawn_writes_;
                    has[0] = &w.has_position, has[1] = &w.has_velocity, has[2] = &w.has_life, has[3] = &w.has_size, has[4] = &w.has_color;
                    has[5] = &w.has_custom;
                } else {
                    ParticleGraphOutput& w = P.writes_;
                    has[0] = &w.has_acceleration, has[1] = &w.has_velocity, has[2] = &w.has_size, has[3] = &w.has_color, has[4] = &w.has_kill;
                    has[5] = &w.has_custom, has[6] = &w.has_event;
                }
                std::uint16_t* regs = spawn ? P.spawn_regs_.data() : P.out_regs_.data();
                for (std::size_t i = 0; i < d.inputs.size() && i < 7 && has[i]; ++i) {
                    const PinDesc& p = d.inputs[i];
                    const bool linked = links_.contains({n.id, p.name});
                    const bool set = linked || n.inputs.find(p.name) != nullptr;
                    *has[i] = set;
                    regs[i] = set ? input_register(n, p) : 0;
                }
                continue;
            }
            std::array<std::uint16_t, 3> src{};
            for (std::size_t i = 0; i < d.inputs.size() && i < 3; ++i) src[i] = input_register(n, d.inputs[i]);
            const NodeOps& ops = lib().ops.at(n.type);
            const bool constant = n.type == "pfx.number" || n.type == "pfx.vector" || n.type == "pfx.color";
            for (std::size_t o = 0; o < d.outputs.size(); ++o) {
                if (constant) { // the literal register is the output
                    outputs_[{id, d.outputs[o].name}] = src[0];
                    continue;
                }
                const std::uint16_t dst = new_register();
                code.push_back({static_cast<std::uint16_t>(ops.ops[o]), dst, src});
                outputs_[{id, d.outputs[o].name}] = dst;
            }
        }
    }

    const ScriptGraph& g_;
    ParticleProgram* program_{nullptr};
    std::vector<GraphDiagnostic> diags_;
    std::map<std::uint32_t, const NodeDesc*> desc_;
    std::map<std::pair<std::uint32_t, std::string>, const GraphLink*> links_;
    std::map<std::pair<std::uint32_t, std::string>, std::uint16_t> outputs_;
    std::vector<std::uint32_t> updates_, spawns_;
    std::vector<std::uint32_t> update_order_, spawn_order_;
    std::set<std::uint32_t> placed_;
};

// ---- VM ----

void ParticleProgram::exec(const std::vector<Instr>& code, const ParticleGraphInput& in, std::vector<Vec4>& r) const {
    r.assign(constants_.begin(), constants_.end());
    const float life = in.life > 0 ? in.life : 1.0f;
    for (const Instr& i : code) {
        const Vec4& a = r[i.src[0]];
        const Vec4& b = r[i.src[1]];
        const Vec4& c = r[i.src[2]];
        Vec4 v{};
        switch (static_cast<Op>(i.op)) {
        case kPosition: v = v4(in.position); break;
        case kVelocity: v = v4(in.velocity); break;
        case kAge: v = splat(in.age); break;
        case kLife: v = splat(in.life); break;
        case kProgress: v = splat(std::clamp(in.age / life, 0.0f, 1.0f)); break;
        case kRandom: v = splat(in.random); break;
        case kSize: v = splat(in.size); break;
        case kColor: v = {in.color.r, in.color.g, in.color.b, in.color.a}; break;
        case kEmitter: v = v4(in.emitter); break;
        case kTime: v = splat(in.time); break;
        case kDt: v = splat(in.dt); break;
        case kIndex: v = splat(in.index); break;
        case kHash: {
            // Mix the particle's random bits with the seed's: an independent 0..1 per seed.
            std::uint32_t rb = 0, sb = 0;
            const float seed = a.x;
            std::memcpy(&rb, &in.random, sizeof rb);
            std::memcpy(&sb, &seed, sizeof sb);
            const std::uint32_t h = hash3(static_cast<std::int32_t>(rb), static_cast<std::int32_t>(sb), 0x5bd1e995);
            v = splat(static_cast<float>(h >> 8) * (1.0f / 16777216.0f));
            break;
        }
        case kAdd: v = {a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w}; break;
        case kSub: v = {a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w}; break;
        case kMul: v = {a.x * b.x, a.y * b.y, a.z * b.z, a.w * b.w}; break;
        case kDiv: {
            const auto d = [](float x, float y) { return y == 0.0f ? 0.0f : x / y; };
            v = {d(a.x, b.x), d(a.y, b.y), d(a.z, b.z), d(a.w, b.w)};
            break;
        }
        case kMin: v = {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z), std::min(a.w, b.w)}; break;
        case kMax: v = {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z), std::max(a.w, b.w)}; break;
        case kLerp:
            v = {a.x + (b.x - a.x) * c.x, a.y + (b.y - a.y) * c.y, a.z + (b.z - a.z) * c.z, a.w + (b.w - a.w) * c.w};
            break;
        case kClamp: {
            const auto cl = [](float x, float lo, float hi) { return std::min(std::max(x, lo), hi); };
            v = {cl(a.x, b.x, c.x), cl(a.y, b.y, c.y), cl(a.z, b.z, c.z), cl(a.w, b.w, c.w)};
            break;
        }
        case kSmoothstep: {
            const float span = b.x - a.x;
            float t = span == 0.0f ? (c.x >= b.x ? 1.0f : 0.0f) : (c.x - a.x) / span;
            t = std::clamp(t, 0.0f, 1.0f);
            v = splat(t * t * (3.0f - 2.0f * t));
            break;
        }
        case kSin: v = splat(std::sin(a.x)); break;
        case kCos: v = splat(std::cos(a.x)); break;
        case kAbs: v = splat(std::fabs(a.x)); break;
        case kLength: v = splat(math::length(xyz(a))); break;
        case kNormalize: {
            const float len = math::length(xyz(a));
            v = len > 1e-12f ? v4(xyz(a) * (1.0f / len)) : Vec4{};
            break;
        }
        case kDot: v = splat(math::dot(xyz(a), xyz(b))); break;
        case kCross: v = v4(math::cross(xyz(a), xyz(b))); break;
        case kCompose: v = {a.x, b.x, c.x, 0}; break;
        case kSplitX: v = splat(a.x); break;
        case kSplitY: v = splat(a.y); break;
        case kSplitZ: v = splat(a.z); break;
        case kSplitW: v = splat(a.w); break;
        case kCustom: v = in.custom; break;
        case kCompose4: v = {a.x, a.y, a.z, b.x}; break;
        case kCurl: v = v4(curl_noise(xyz(a), b.x, std::isfinite(in.time * c.x) ? std::fmod(in.time * c.x, 2.0f * math::kPi * 100.0f) : 0.0f)); break;
        case kNoise: v = splat(value_noise(xyz(a) * b.x)); break;
        case kGreater: v = splat(a.x > b.x ? 1.0f : 0.0f); break;
        case kLess: v = splat(a.x < b.x ? 1.0f : 0.0f); break;
        case kAnd: v = splat(a.x != 0.0f && b.x != 0.0f ? 1.0f : 0.0f); break;
        case kOr: v = splat(a.x != 0.0f || b.x != 0.0f ? 1.0f : 0.0f); break;
        case kNot: v = splat(a.x == 0.0f ? 1.0f : 0.0f); break;
        case kSelect: v = a.x != 0.0f ? b : c; break;
        }
        r[i.dst] = v;
    }
}

void ParticleProgram::spawn(const ParticleGraphInput& in, ParticleSpawnOutput& out, std::vector<Vec4>& r) const {
    out = spawn_writes_;
    if (!has_spawn_) return;
    exec(spawn_code_, in, r);
    const auto finite3 = [](Vec3 x) { return std::isfinite(x.x) && std::isfinite(x.y) && std::isfinite(x.z); };
    if (out.has_position) {
        out.position = xyz(r[spawn_regs_[0]]);
        if (!finite3(out.position)) out.has_position = false;
    }
    if (out.has_velocity) {
        out.velocity = xyz(r[spawn_regs_[1]]);
        if (!finite3(out.velocity)) out.has_velocity = false;
    }
    if (out.has_life) {
        out.life = r[spawn_regs_[2]].x;
        if (!std::isfinite(out.life)) out.has_life = false;
        else out.life = std::max(out.life, 0.001f);
    }
    if (out.has_size) {
        out.size = r[spawn_regs_[3]].x;
        if (!std::isfinite(out.size)) out.size = 1.0f;
        out.size = std::max(out.size, 0.0f);
    }
    if (out.has_color) {
        const Vec4& c = r[spawn_regs_[4]];
        out.color = {c.x, c.y, c.z, c.w};
        if (!(std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z) && std::isfinite(c.w))) out.color = {1, 1, 1, 1};
    }
    if (out.has_custom) {
        const Vec4& c = r[spawn_regs_[5]];
        out.custom = c;
        if (!(std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z) && std::isfinite(c.w))) out.custom = {};
    }
}

void ParticleProgram::run(const ParticleGraphInput& in, ParticleGraphOutput& out, std::vector<Vec4>& r) const {
    out = writes_;
    if (!has_update_) return;
    exec(code_, in, r);
    const auto finite3 = [](Vec3 x) { return std::isfinite(x.x) && std::isfinite(x.y) && std::isfinite(x.z); };
    if (out.has_acceleration) {
        out.acceleration = xyz(r[out_regs_[0]]);
        if (!finite3(out.acceleration)) out.acceleration = {};
    }
    if (out.has_velocity) {
        out.velocity = xyz(r[out_regs_[1]]);
        if (!finite3(out.velocity)) out.has_velocity = false;
    }
    if (out.has_size) {
        out.size = r[out_regs_[2]].x;
        if (!std::isfinite(out.size)) out.size = 1.0f;
        out.size = std::max(out.size, 0.0f);
    }
    if (out.has_color) {
        const Vec4& c = r[out_regs_[3]];
        out.color = {c.x, c.y, c.z, c.w};
        if (!(std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z) && std::isfinite(c.w))) out.color = {1, 1, 1, 1};
    }
    if (out.has_kill) out.kill = r[out_regs_[4]].x != 0.0f;
    if (out.has_custom) {
        const Vec4& c = r[out_regs_[5]];
        out.custom = c;
        if (!(std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z) && std::isfinite(c.w))) out.has_custom = false;
    }
    if (out.has_event) out.event = r[out_regs_[6]].x != 0.0f;
}

// ---- public API ----

std::span<const NodeDesc> particle_node_library() { return lib().nodes; }

std::vector<GraphDiagnostic> validate_particle_graph(const ScriptGraph& graph) { return ParticleCompiler(graph).run().diagnostics; }

ParticleGraphCompiled compile_particle_graph(const ScriptGraph& graph) { return ParticleCompiler(graph).run(); }

std::string ParticleGraphCompiled::error_text() const {
    std::string out;
    for (const auto& d : diagnostics) {
        if (d.severity != GraphDiagnostic::Severity::Error) continue;
        if (!out.empty()) out += "\n";
        out += d.node ? std::format("node {}: {}", d.node, d.message) : d.message;
    }
    return out;
}

Result<std::shared_ptr<const ParticleProgram>> compile_particle_graph_text(std::string_view text) {
    auto parsed = parse_graph(text);
    if (!parsed) return std::move(parsed).error();
    if (parsed->domain != GraphDomain::Particle)
        return make_error(ErrorCode::InvalidArgument, "not a particle graph (\"domain\" must be \"particle\")");
    ParticleGraphCompiled c = compile_particle_graph(*parsed);
    if (!c.ok()) return make_error(ErrorCode::InvalidArgument, c.error_text());
    return std::move(c.program);
}

ScriptGraph starter_particle_graph() {
    ScriptGraph g;
    g.domain = GraphDomain::Particle;
    const std::uint32_t particle = g.add_node("pfx.particle", 0.0f, 0.0f);
    const std::uint32_t curl = g.add_node("pfx.curl_noise", 260.0f, 0.0f);
    g.node(curl)->inputs.set("frequency", Value(0.4));
    const std::uint32_t scale = g.add_node("pfx.vscale", 520.0f, 0.0f);
    g.node(scale)->inputs.set("s", Value(3.0));
    const std::uint32_t fade = g.add_node("pfx.smoothstep", 260.0f, 200.0f);
    g.node(fade)->inputs.set("edge0", Value(1.0));
    g.node(fade)->inputs.set("edge1", Value(0.6));
    const std::uint32_t tint = g.add_node("pfx.color_lerp", 520.0f, 200.0f);
    g.node(tint)->inputs.set("a", col(1, 1, 1, 0));
    g.node(tint)->inputs.set("b", col(1, 1, 1, 1));
    const std::uint32_t update = g.add_node(std::string(kParticleUpdateNode), 780.0f, 100.0f);
    // Spawn (ADR-2514): each particle leaves along the next golden-angle step of a ring.
    const std::uint32_t angle = g.add_node("pfx.multiply", 260.0f, 420.0f);
    g.node(angle)->inputs.set("b", Value(2.39996));
    const std::uint32_t sin = g.add_node("pfx.sin", 520.0f, 380.0f);
    const std::uint32_t cos = g.add_node("pfx.cos", 520.0f, 460.0f);
    const std::uint32_t dir = g.add_node("pfx.compose", 700.0f, 420.0f);
    g.node(dir)->inputs.set("y", Value(1.5));
    const std::uint32_t speed = g.add_node("pfx.vscale", 880.0f, 420.0f);
    g.node(speed)->inputs.set("s", Value(1.5));
    const std::uint32_t spawn = g.add_node(std::string(kParticleSpawnNode), 1060.0f, 420.0f);
    (void)g.connect(particle, "index", angle, "a");
    (void)g.connect(angle, "result", sin, "x");
    (void)g.connect(angle, "result", cos, "x");
    (void)g.connect(cos, "result", dir, "x");
    (void)g.connect(sin, "result", dir, "z");
    (void)g.connect(dir, "vector", speed, "v");
    (void)g.connect(speed, "result", spawn, "velocity");
    (void)g.connect(particle, "position", curl, "position");
    (void)g.connect(curl, "force", scale, "v");
    (void)g.connect(scale, "result", update, "acceleration");
    (void)g.connect(particle, "progress", fade, "x");
    (void)g.connect(fade, "result", tint, "t");
    (void)g.connect(tint, "result", update, "color");
    return g;
}

} // namespace gamut::graph
