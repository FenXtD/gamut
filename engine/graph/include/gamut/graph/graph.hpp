// SPDX-License-Identifier: Apache-2.0
// Visual scripting graphs (ADR-0058).
//
// A `.vgraph` asset is a JSON document of typed nodes and links that compiles to an ordinary Luau
// script module, so graphs run in the same sandboxed ScriptHost as hand-written scripts (hot
// reload, budgets, per-entity properties, every scripting API).
//
// - Event nodes ("event.update", "event.collision_enter", ...) become module methods. Their exec
//   output starts a chain of statement nodes; flow nodes (branch, sequence, for range, do once)
//   become structured Luau control flow. While loops, Flip Flop and Delay are flow nodes too.
// - On Event nodes ("event.custom") filter the `on_event` callback by name; Send Event emits
//   through the scene's event bus. Delay is latent: it starts a saved per-entity timer and its
//   `completed` path runs from `on_event` when the timer fires (ADR-0269).
// - User functions (ADR-0269) are declared on the graph with typed inputs and outputs. A Function
//   Entry node becomes a module method `M:<name>(...)`, Return ends it with values, and Call
//   Function nodes call it on the same instance. Functions may call each other and recurse.
// - Pure nodes (math, logic, input queries, getters) are inlined as expressions where they are
//   used. Statement nodes with data outputs store them in locals of the event function.
// - Graph variables become fields of `self`: exposed ones are module fields (editable per entity
//   in the inspector, like a script's own fields), private ones are hidden from the editor.
//
// Serialization is deterministic: nodes sorted by id, links sorted, object keys in a fixed order.
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::graph {

// Vec2/Vec4 exist for material graphs (ADR-0062); in material graphs Number is a GLSL float and
// Vector a vec3.
// Points is a procedural graph's point set (ADR-2501).
enum class PinType : std::uint8_t { Exec, Any, Number, Bool, String, Vector, Entity, Vec2, Vec4, Points };
[[nodiscard]] std::string_view pin_type_name(PinType t) noexcept;
[[nodiscard]] bool parse_pin_type(std::string_view name, PinType& out) noexcept;
// What a graph compiles to: a Luau script module (.vgraph), a surface shader (.vmatgraph,
// ADR-0062) or placed points (.vpcg, evaluated on the CPU, ADR-2501). All share this document
// model, serialization and the editor canvas.
// Particle: per-particle update graphs (.vpfx, run on the CPU every simulation step, ADR-2511).
// Sound: procedural sound assets (.vsnd, synthesised to a clip when the audio engine opens one, ADR-2512).
enum class GraphDomain : std::uint8_t { Script, Material, Procedural, Particle, Sound };

// Whether a link from an output of type `from` may feed an input of type `to`. In material
// graphs every numeric type converts to every other (splat, truncate or pad).
[[nodiscard]] bool pin_types_compatible(PinType from, PinType to, GraphDomain domain = GraphDomain::Script) noexcept;

struct PinDesc {
    std::string name;
    PinType type{PinType::Any};
    json::Value default_value; // literal used when a data input is not linked
    std::string label;         // shown instead of the name when set (Switch cases show their value)
};

enum class NodeKind : std::uint8_t {
    Event,     // entry point: a module method
    Statement, // exec in/out, runs `code`
    Pure,      // no exec pins, inlined as an expression per output
    Branch,
    Sequence,
    ForRange,
    DoOnce,
    GetVariable,
    SetVariable,
    CustomEvent,   // "On Event": a branch of on_event filtered by config.event (empty: any event)
    FunctionEntry, // start of a user function (config.function)
    FunctionReturn,
    FunctionCall,
    Delay,
    While,
    FlipFlop,
    // ADR-0360: Blueprint-style flow control.
    Switch,   // runs the output whose case equals the value (config.cases), else default
    Gate,     // enter/open/close/toggle exec inputs; exit runs while the gate is open (per entity)
    Cooldown, // lets execution through at most once every N seconds (per entity), else blocked
    Break,    // leaves the innermost For Range or While loop
    Reroute,  // an exec knot: in -> out, only for tidying wires
};

struct NodeDesc {
    std::string type;     // "math.add"
    std::string category; // "Math"
    std::string title;    // "Add"
    std::string tooltip;
    NodeKind kind{NodeKind::Statement};
    std::vector<PinDesc> inputs;  // exec pins first for statements
    std::vector<PinDesc> outputs;
    // Event: Luau method name ("update"); parameters are the data outputs in order.
    // CustomEvent: the fixed event name of a ready-made On Event node ("damaged"), empty for the generic one.
    std::string method;
    // Statement: Luau statement template; Pure: one expression template per output (same order).
    // `{pin}` is an input expression, `{=pin}` the local holding an output, `{self}` the instance.
    std::string code;
    std::vector<std::string> output_code;
};

// Sequence nodes take 2..kMaxSequenceOutputs outputs (config.outputs, default 3); Switch nodes up
// to kMaxSwitchCases cases (config.cases).
inline constexpr int kMaxSequenceOutputs = 16;
inline constexpr std::size_t kMaxSwitchCases = 64;

// Math Expression nodes (math.expression, ADR-0361) turn one typed formula such as
// "a * 2 + sin(b)" into a single node: every name that is not a function or constant becomes a
// Number input pin, in order of first use. Supported: numbers, + - * / % ^, unary -, parentheses,
// the constants pi, tau and e, and abs, sign, floor, ceil, round, frac, sqrt, exp, log, pow, sin,
// cos, tan, asin, acos, atan, atan2, min, max, clamp, lerp, saturate, deg, rad.
inline constexpr std::size_t kMaxExpressionInputs = 16;
struct MathExpression {
    std::vector<std::string> inputs; // input pin names
    std::string code;                // Luau with {name} placeholders for the inputs
    std::string error;               // empty when the formula is valid
    [[nodiscard]] bool ok() const noexcept { return error.empty(); }
};
[[nodiscard]] MathExpression parse_math_expression(std::string_view text);
struct GraphNode;
// A Math Expression node's formula (config.expression, default "a + b").
[[nodiscard]] std::string_view math_expression_text(const GraphNode& n);

// Every built-in node type, in palette order.
[[nodiscard]] std::span<const NodeDesc> node_library();
[[nodiscard]] std::span<const NodeDesc> node_library(GraphDomain domain);
// Searches every domain (node types are unique across domains: material nodes start with "mat.",
// procedural ones with "pcg.").
[[nodiscard]] const NodeDesc* find_node_desc(std::string_view type);
[[nodiscard]] const NodeDesc* find_node_desc(std::string_view type, GraphDomain domain);

struct GraphVariable {
    std::string name; // Luau identifier, no leading underscore
    PinType type{PinType::Number};
    json::Value default_value;
    bool exposed{true}; // editable per entity in the inspector
};

// An input or output of a user function.
struct GraphParam {
    std::string name; // Luau identifier
    PinType type{PinType::Number};
    json::Value default_value; // inputs: literal used when a Call's pin is not linked
};

struct GraphFunction {
    std::string name; // Luau identifier; becomes the method M:<name>
    std::string description;
    std::vector<GraphParam> inputs;
    std::vector<GraphParam> outputs;
    // Function-local variables: Get/Set Variable nodes inside the function read and write a fresh
    // copy on every call (so recursion is safe). They shadow graph variables of the same name.
    std::vector<GraphVariable> locals;
    [[nodiscard]] const GraphVariable* local(std::string_view local_name) const noexcept;
};

// An editor-only frame drawn behind nodes, with a title. Never affects the compiled script.
struct GraphComment {
    std::uint32_t id{0};
    std::string text;
    float x{0.0f}, y{0.0f}, width{320.0f}, height{200.0f};
    float color[3]{0.30f, 0.34f, 0.42f};
};

struct GraphNode {
    std::uint32_t id{0};
    std::string type;
    float x{0.0f}, y{0.0f};                // editor position
    json::Value inputs = json::Value::object(); // pin -> literal for unlinked data inputs
    json::Value config = json::Value::object(); // e.g. {"variable": "speed"}
    std::string comment;
    bool breakpoint{false}; // the source debugger stops before this node runs (ADR-0269)
};

struct GraphLink {
    std::uint32_t from_node{0};
    std::string from_pin;
    std::uint32_t to_node{0};
    std::string to_pin;
    friend bool operator==(const GraphLink&, const GraphLink&) = default;
};

struct ScriptGraph {
    // Version 2 adds functions, comment frames and breakpoints. Graphs that use none of them are
    // still written as version 1, so existing files do not change and older builds can open them.
    static constexpr std::uint32_t kVersion = 2;
    GraphDomain domain{GraphDomain::Script}; // serialized as "domain": "material" / "procedural" when not a script
    std::vector<GraphVariable> variables;
    std::vector<GraphNode> nodes;
    std::vector<GraphLink> links;
    std::vector<GraphFunction> functions;
    std::vector<GraphComment> comments;
    std::uint32_t next_id{1};

    [[nodiscard]] GraphNode* node(std::uint32_t id) noexcept;
    [[nodiscard]] const GraphNode* node(std::uint32_t id) const noexcept;
    [[nodiscard]] const GraphVariable* variable(std::string_view name) const noexcept;
    // A graph variable, or else a local of any function (for pin types and validation).
    [[nodiscard]] const GraphVariable* variable_or_local(std::string_view name) const noexcept;
    [[nodiscard]] const GraphFunction* function(std::string_view name) const noexcept;
    [[nodiscard]] GraphComment* comment(std::uint32_t id) noexcept;
    // Adds a comment frame and returns its id (ids are shared with nodes).
    std::uint32_t add_comment(std::string text, float x, float y, float width, float height);
    void remove_comment(std::uint32_t id);
    // The format version this graph needs (1 unless it uses functions, comments or breakpoints).
    [[nodiscard]] std::uint32_t required_version() const noexcept;
    // Adds a node of `type` (not checked against the library) and returns its id.
    std::uint32_t add_node(std::string type, float x = 0.0f, float y = 0.0f);
    // Removes a node and every link touching it.
    void remove_node(std::uint32_t id);
    // Adds a link; a data input or exec output keeps only its newest link. False when the
    // endpoints do not exist or the pin types do not match.
    bool connect(std::uint32_t from_node, std::string_view from_pin, std::uint32_t to_node, std::string_view to_pin);
    void disconnect_input(std::uint32_t node, std::string_view pin);
    // The pins of a node, resolved for variable nodes (their value pin takes the variable's type)
    // and function nodes (their pins are the function's inputs and outputs).
    [[nodiscard]] std::vector<PinDesc> input_pins(const GraphNode& n) const;
    [[nodiscard]] std::vector<PinDesc> output_pins(const GraphNode& n) const;
};

[[nodiscard]] json::Value graph_to_json(const ScriptGraph& graph);
[[nodiscard]] Result<ScriptGraph> graph_from_json(const json::Value& doc);
[[nodiscard]] Result<ScriptGraph> parse_graph(std::string_view text);
[[nodiscard]] std::string serialize_graph(const ScriptGraph& graph);

struct GraphDiagnostic {
    enum class Severity : std::uint8_t { Error, Warning };
    Severity severity{Severity::Error};
    std::uint32_t node{0}; // 0: the graph itself
    std::string pin;
    std::string message;
};

struct GraphCompileOptions {
    std::string source_name; // shown in the generated header, e.g. "scripts/door.vgraph"
    // Emits `__vg_trace(node)` at every event entry and before every statement (editor debugging,
    // ADR-0058/0060). The recorder comes from the host's `__vg_trace_for(source_name)` when present.
    bool trace{false};
};

struct CompiledGraph {
    std::string source;                    // Luau module; empty when there are errors
    std::vector<std::uint32_t> line_nodes; // node emitted on each line (index = line - 1, 0 = none)
    std::vector<GraphDiagnostic> diagnostics;
    [[nodiscard]] bool ok() const noexcept;
    // The node a runtime error at `line` belongs to (0 when unknown).
    [[nodiscard]] std::uint32_t node_at_line(std::uint32_t line) const noexcept;
    // The first generated line of `node` (1-based; 0 when it emitted nothing). Graph breakpoints
    // are source breakpoints on these lines.
    [[nodiscard]] std::uint32_t first_line_of(std::uint32_t node) const noexcept;
    // first_line_of for every node with `breakpoint` set that produced code (sorted, unique).
    [[nodiscard]] std::vector<std::uint32_t> breakpoint_lines(const ScriptGraph& graph) const;
    // "node 12 (Branch): message" lines for every error.
    [[nodiscard]] std::string error_text() const;
};

// Validates and compiles. Errors leave `source` empty; warnings (unreachable nodes) do not.
[[nodiscard]] CompiledGraph compile_graph(const ScriptGraph& graph, const GraphCompileOptions& options = {});
// Validation only (the diagnostics compile_graph would report; material and procedural graphs are
// validated by validate_material_graph and validate_procedural_graph).
[[nodiscard]] std::vector<GraphDiagnostic> validate_graph(const ScriptGraph& graph);

// The node pin a generated Luau local holds ("n12_entity" -> {12, "entity"}), for showing
// debugger locals as graph pin values. False for locals the compiler did not generate.
[[nodiscard]] bool pin_of_local(std::string_view local, std::uint32_t& node, std::string& pin);

// Rewrites "<chunk>:LINE:" locations in a Luau error message to name the graph node.
[[nodiscard]] std::string annotate_graph_error(std::string_view message, const CompiledGraph& compiled,
                                               const ScriptGraph& graph);

} // namespace gamut::graph
