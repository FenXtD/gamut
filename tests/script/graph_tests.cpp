// SPDX-License-Identifier: Apache-2.0
// Visual scripting graphs (ADR-0058): node library, deterministic serialization, validation,
// compilation to Luau and running compiled graphs in the ScriptHost.
#include "gamut/ai/ai.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/graph/graph.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/script/graph.hpp" // deprecated forwarding header, kept for source compatibility
#include "gamut/script/script.hpp"

#include "doctest.h"
#include "../timing_budget.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <ostream>
#include <set>
#include <type_traits>
#if !defined(_WIN32)
#include <pthread.h>
#endif

using namespace gamut;
using namespace gamut::script;
using namespace gamut::graph;
using scene::Entity;
using scene::Scene;

namespace {

struct GraphDir {
    std::filesystem::path path;
    GraphDir() {
        path = std::filesystem::temp_directory_path() / ("gamut_graph_" + Uuid::generate().to_string().substr(0, 8));
        std::filesystem::create_directories(path / "scripts");
    }
    ~GraphDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    // Every write gets a later mtime, so reload_changed sees rewrites even within one timestamp
    // tick on a loaded machine.
    void write(const std::string& rel, const std::string& text) {
        REQUIRE(fs::write_text_atomic(path / rel, text).ok());
        std::filesystem::last_write_time(path / rel,
                                         std::filesystem::file_time_type::clock::now() + std::chrono::seconds(++writes));
    }
    int writes{0};
};

struct Keys final : gameplay::InputSource {
    std::set<std::string, std::less<>> down;
    bool key_down(std::string_view k) const override { return down.contains(k); }
    bool key_pressed(std::string_view k) const override { return down.contains(k); }
    bool key_released(std::string_view) const override { return false; }
    bool mouse_down(int) const override { return false; }
    bool mouse_pressed(int) const override { return false; }
    math::Vec2 mouse_position() const override { return {}; }
    math::Vec2 mouse_delta() const override { return {}; }
};

bool has_error(const std::vector<GraphDiagnostic>& diags, std::uint32_t node, std::string_view text) {
    return std::any_of(diags.begin(), diags.end(), [&](const GraphDiagnostic& d) {
        return d.severity == GraphDiagnostic::Severity::Error && (node == 0 || d.node == node) &&
               d.message.find(text) != std::string::npos;
    });
}

// A mover: On Update -> Branch(key D held) -> Translate(self, (speed * dt, 0, 0)) -> Set count = count + 1.
ScriptGraph mover_graph() {
    ScriptGraph g;
    g.variables.push_back({"speed", PinType::Number, json::Value(2), true});
    g.variables.push_back({"count", PinType::Number, json::Value(0), false});
    const auto update = g.add_node("event.update", 0, 0);
    const auto key = g.add_node("input.key_down", 0, 120);
    g.node(key)->inputs.set("key", "D");
    const auto branch = g.add_node("flow.branch", 200, 0);
    const auto speed = g.add_node("variable.get", 0, 200);
    g.node(speed)->config.set("variable", "speed");
    const auto mul = g.add_node("math.multiply", 150, 200);
    const auto make = g.add_node("vector.make", 300, 200);
    const auto move = g.add_node("entity.translate", 400, 0);
    const auto get_count = g.add_node("variable.get", 400, 200);
    g.node(get_count)->config.set("variable", "count");
    const auto add = g.add_node("math.add", 500, 200);
    g.node(add)->inputs.set("b", 1);
    const auto set_count = g.add_node("variable.set", 600, 0);
    g.node(set_count)->config.set("variable", "count");
    REQUIRE(g.connect(update, "out", branch, "in"));
    REQUIRE(g.connect(key, "held", branch, "condition"));
    REQUIRE(g.connect(branch, "true", move, "in"));
    REQUIRE(g.connect(speed, "value", mul, "a"));
    REQUIRE(g.connect(update, "dt", mul, "b"));
    REQUIRE(g.connect(mul, "result", make, "x"));
    REQUIRE(g.connect(make, "vector", move, "delta"));
    REQUIRE(g.connect(move, "out", set_count, "in"));
    REQUIRE(g.connect(get_count, "value", add, "a"));
    REQUIRE(g.connect(add, "result", set_count, "value"));
    return g;
}

} // namespace

// The graph model moved from gamut::script to gamut::graph; the old names must keep compiling.
static_assert(std::is_same_v<gamut::script::ScriptGraph, gamut::graph::ScriptGraph>);
static_assert(std::is_same_v<gamut::script::CompiledGraph, gamut::graph::CompiledGraph>);

TEST_CASE("graph: every library node compiles to valid Luau") {
    std::set<std::string> types;
    for (const NodeDesc& d : node_library()) {
        CAPTURE(d.type);
        CHECK(types.insert(d.type).second);
        CHECK(find_node_desc(d.type) == &d);
        if (d.kind == NodeKind::Pure) CHECK(d.output_code.size() == d.outputs.size());
        ScriptGraph g;
        g.variables.push_back({"v", PinType::Number, json::Value(1), true});
        g.functions.push_back({"f", "", {{"a", PinType::Number, json::Value(2)}}, {{"r", PinType::Number, {}}}});
        const bool entry = d.kind == NodeKind::Event || d.kind == NodeKind::CustomEvent || d.kind == NodeKind::FunctionEntry;
        // Return must run inside a function; Call needs the function to have an entry.
        std::uint32_t start = 0;
        if (d.kind == NodeKind::FunctionReturn) {
            start = g.add_node("function.entry");
            g.node(start)->config.set("function", "f");
        } else if (!entry) {
            start = g.add_node("event.start");
        }
        if (d.kind == NodeKind::FunctionCall) {
            const auto fe = g.add_node("function.entry");
            g.node(fe)->config.set("function", "f");
        }
        const auto n = g.add_node(d.type);
        if (d.kind == NodeKind::GetVariable || d.kind == NodeKind::SetVariable) g.node(n)->config.set("variable", "v");
        if (d.kind == NodeKind::FunctionEntry || d.kind == NodeKind::FunctionCall || d.kind == NodeKind::FunctionReturn)
            g.node(n)->config.set("function", "f");
        if (d.kind == NodeKind::CustomEvent) g.node(n)->config.set("event", "ping");
        if (entry) {
            const auto log = g.add_node("debug.log");
            CHECK(g.connect(n, "out", log, "in"));
            const auto outs = g.output_pins(*g.node(n));
            if (outs.size() > 1) CHECK(g.connect(n, outs[1].name, log, "message"));
        } else if (d.kind == NodeKind::Pure || d.kind == NodeKind::GetVariable) {
            const auto log = g.add_node("debug.log");
            CHECK(g.connect(start, "out", log, "in"));
            auto prev = log;
            for (const PinDesc& out : d.outputs) {
                const auto l2 = g.add_node("debug.log");
                CHECK(g.connect(n, out.name, l2, "message"));
                CHECK(g.connect(prev, "out", l2, "in"));
                prev = l2;
            }
        } else if (d.kind == NodeKind::Break) {
            // Break must sit inside a loop body.
            const auto loop = g.add_node("flow.for_range");
            CHECK(g.connect(start, "out", loop, "in"));
            CHECK(g.connect(loop, "body", n, "in"));
        } else {
            // The first exec input (Gate's is "enter").
            const auto ins = g.input_pins(*g.node(n));
            REQUIRE_FALSE(ins.empty());
            CHECK(g.connect(start, "out", n, ins.front().name));
        }
        const CompiledGraph c = compile_graph(g, {.source_name = "test.vgraph"});
        INFO(c.error_text());
        REQUIRE(c.ok());
        INFO(c.source);
        CHECK(check_syntax(c.source, "test.vgraph").ok());
    }
    CHECK(types.size() > 120);
}

TEST_CASE("graph: serialization is deterministic and round-trips") {
    ScriptGraph g = mover_graph();
    g.node(1)->comment = "entry";
    const std::string text = serialize_graph(g);
    auto parsed = parse_graph(text);
    REQUIRE(parsed.ok());
    CHECK(serialize_graph(*parsed) == text);
    // Node and link order, and the order inputs were set, do not change the file.
    ScriptGraph shuffled = g;
    std::reverse(shuffled.nodes.begin(), shuffled.nodes.end());
    std::reverse(shuffled.links.begin(), shuffled.links.end());
    CHECK(serialize_graph(shuffled) == text);
    CHECK(compile_graph(*parsed).source == compile_graph(g).source);
    CHECK(parsed->next_id == g.next_id);
    CHECK(parsed->node(1)->comment == "entry");
    CHECK(parsed->variable("count")->exposed == false);
    // Wrong documents are rejected.
    CHECK_FALSE(parse_graph("{\"format\":\"other\"}").ok());
    CHECK_FALSE(parse_graph("{\"format\":\"gamut.graph\",\"version\":99}").ok());
    CHECK_FALSE(parse_graph("{\"format\":\"gamut.graph\",\"version\":1,\"nodes\":[{\"type\":\"x\"}]}").ok());
    CHECK_FALSE(parse_graph("not json").ok());
}

TEST_CASE("graph: editing keeps one link per data input and exec output") {
    ScriptGraph g;
    const auto start = g.add_node("event.start");
    const auto a = g.add_node("debug.log");
    const auto b = g.add_node("debug.log");
    const auto num = g.add_node("const.number");
    const auto text = g.add_node("const.string");
    CHECK(g.connect(start, "out", a, "in"));
    CHECK(g.connect(start, "out", b, "in")); // replaces the first exec link
    CHECK(g.links.size() == 1);
    CHECK(g.connect(num, "value", a, "message"));
    CHECK(g.connect(text, "value", a, "message")); // replaces
    CHECK(g.links.size() == 2);
    const auto pos = g.add_node("entity.set_position");
    CHECK_FALSE(g.connect(num, "value", pos, "position")); // number -> vector
    CHECK_FALSE(g.connect(start, "out", pos, "position"));  // exec -> data
    CHECK_FALSE(g.connect(a, "nope", b, "in"));
    g.remove_node(a);
    CHECK(g.links.size() == 1);
    g.disconnect_input(b, "in");
    CHECK(g.links.empty());
}

TEST_CASE("graph: validation reports errors on the right nodes") {
    {
        ScriptGraph g;
        const auto n = g.add_node("does.not_exist");
        CHECK(has_error(validate_graph(g), n, "unknown node type"));
    }
    {
        ScriptGraph g;
        g.add_node("event.update");
        const auto dup = g.add_node("event.update");
        CHECK(has_error(validate_graph(g), dup, "more than once"));
    }
    {
        ScriptGraph g; // exec loop
        const auto start = g.add_node("event.start");
        const auto a = g.add_node("debug.log");
        const auto b = g.add_node("debug.log");
        g.connect(start, "out", a, "in");
        g.connect(a, "out", b, "in");
        g.connect(b, "out", a, "in");
        CHECK(has_error(validate_graph(g), a, "exec loop"));
    }
    {
        ScriptGraph g; // data loop through two pure nodes
        const auto start = g.add_node("event.start");
        const auto log = g.add_node("debug.log");
        const auto x = g.add_node("math.add");
        const auto y = g.add_node("math.add");
        g.connect(start, "out", log, "in");
        g.connect(x, "result", log, "message");
        g.connect(y, "result", x, "a");
        g.connect(x, "result", y, "a");
        CHECK(has_error(validate_graph(g), 0, "data loop"));
    }
    {
        ScriptGraph g; // a statement output used from another event
        const auto start = g.add_node("event.start");
        const auto spawn = g.add_node("scene.spawn");
        const auto update = g.add_node("event.update");
        const auto destroy = g.add_node("entity.destroy");
        g.connect(start, "out", spawn, "in");
        g.connect(update, "out", destroy, "in");
        g.connect(spawn, "entity", destroy, "entity");
        CHECK(has_error(validate_graph(g), destroy, "same event"));
    }
    {
        ScriptGraph g; // links written by hand: type mismatch and two links into one input
        const auto start = g.add_node("event.start");
        const auto pos = g.add_node("entity.set_position");
        const auto n1 = g.add_node("const.number");
        const auto v1 = g.add_node("const.vector");
        const auto v2 = g.add_node("const.vector");
        g.connect(start, "out", pos, "in");
        g.links.push_back({n1, "value", pos, "position"});
        CHECK(has_error(validate_graph(g), pos, "cannot connect number"));
        g.links.pop_back();
        g.links.push_back({v1, "value", pos, "position"});
        g.links.push_back({v2, "value", pos, "position"});
        CHECK(has_error(validate_graph(g), pos, "only have one link"));
        g.links.push_back({start, "out", n1, "in"});
        CHECK(has_error(validate_graph(g), n1, "does not have"));
    }
    {
        ScriptGraph g; // variables
        g.variables.push_back({"update", PinType::Number, {}, true});
        g.variables.push_back({"_hidden", PinType::Number, {}, true});
        g.variables.push_back({"ok", PinType::Number, {}, true});
        g.variables.push_back({"ok", PinType::Bool, {}, true});
        const auto get = g.add_node("variable.get");
        g.node(get)->config.set("variable", "missing");
        const auto diags = validate_graph(g);
        CHECK(has_error(diags, 0, "variable name 'update'"));
        CHECK(has_error(diags, 0, "variable name '_hidden'"));
        CHECK(has_error(diags, 0, "declared twice"));
        CHECK(has_error(diags, get, "unknown variable"));
    }
    {
        ScriptGraph g; // unreachable statement: a warning, still compiles
        g.add_node("event.start");
        const auto orphan = g.add_node("debug.log");
        const CompiledGraph c = compile_graph(g);
        CHECK(c.ok());
        REQUIRE(c.diagnostics.size() == 1);
        CHECK(c.diagnostics[0].severity == GraphDiagnostic::Severity::Warning);
        CHECK(c.diagnostics[0].node == orphan);
    }
}

TEST_CASE("graph: compiled source maps lines to nodes and literals are escaped") {
    ScriptGraph g;
    const auto start = g.add_node("event.start");
    const auto log = g.add_node("debug.log");
    g.node(log)->inputs.set("message", "quote \" backslash \\ newline \n end");
    g.connect(start, "out", log, "in");
    const CompiledGraph c = compile_graph(g, {.source_name = "scripts/t.vgraph"});
    REQUIRE(c.ok());
    CHECK(check_syntax(c.source, "t").ok());
    CHECK(c.source.find("\\\"") != std::string::npos);
    CHECK(c.source.find("\\n") != std::string::npos);
    std::uint32_t log_line = 0;
    for (std::uint32_t i = 1; i <= c.line_nodes.size(); ++i)
        if (c.node_at_line(i) == log) log_line = i;
    CHECK(log_line > 0);
    CHECK(c.node_at_line(0) == 0);
    CHECK(c.node_at_line(99999) == 0);
    const std::string msg = annotate_graph_error(std::format("scripts/t.vgraph:{}: boom", log_line), c, g);
    CHECK(msg.find(std::format("[node {} Log]", log)) != std::string::npos);
    const CompiledGraph traced = compile_graph(g, {.source_name = "t", .trace = true});
    CHECK(traced.source.find(std::format("__vg_trace({})", log)) != std::string::npos);
    CHECK(check_syntax(traced.source, "t").ok());
}

TEST_CASE("graph: compiled graphs run in the script host with per-entity properties") {
    GraphDir d;
    d.write("scripts/mover.vgraph", serialize_graph(mover_graph()));
    // Loop/once/sequence graph: start sums 1..4 into total, once adds 100, sequence logs.
    ScriptGraph flow;
    flow.variables.push_back({"total", PinType::Number, json::Value(0), true});
    const auto start = flow.add_node("event.start");
    const auto seq = flow.add_node("flow.sequence");
    const auto loop = flow.add_node("flow.for_range");
    flow.node(loop)->inputs.set("last", 4);
    const auto get = flow.add_node("variable.get");
    flow.node(get)->config.set("variable", "total");
    const auto add = flow.add_node("math.add");
    const auto set = flow.add_node("variable.set");
    flow.node(set)->config.set("variable", "total");
    const auto once = flow.add_node("flow.do_once");
    const auto get2 = flow.add_node("variable.get");
    flow.node(get2)->config.set("variable", "total");
    const auto add2 = flow.add_node("math.add");
    flow.node(add2)->inputs.set("b", 100);
    const auto set2 = flow.add_node("variable.set");
    flow.node(set2)->config.set("variable", "total");
    REQUIRE(flow.connect(start, "out", seq, "in"));
    REQUIRE(flow.connect(seq, "then_0", loop, "in"));
    REQUIRE(flow.connect(loop, "body", set, "in"));
    REQUIRE(flow.connect(get, "value", add, "a"));
    REQUIRE(flow.connect(loop, "index", add, "b"));
    REQUIRE(flow.connect(add, "result", set, "value"));
    REQUIRE(flow.connect(seq, "then_1", once, "in"));
    REQUIRE(flow.connect(once, "out", set2, "in"));
    REQUIRE(flow.connect(get2, "value", add2, "a"));
    REQUIRE(flow.connect(add2, "result", set2, "value"));
    d.write("scripts/flow.vgraph", serialize_graph(flow));

    script::register_components();
    Scene s;
    const Entity a = s.create("A");
    s.world().add<ScriptComponent>(a).script = "scripts/mover.vgraph";
    const Entity b = s.create("B");
    auto& bc = s.world().add<ScriptComponent>(b);
    bc.script = "scripts/mover.vgraph";
    bc.properties.set("speed", 10);
    const Entity c = s.create("C");
    s.world().add<ScriptComponent>(c).script = "scripts/flow.vgraph";
    HostOptions o;
    o.assets_root = d.path;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    Keys keys;
    gameplay::FrameTime t;
    t.dt = 0.5f;
    (*host)->update(s, t, &keys); // D not held: nothing moves
    CHECK(s.world().get<scene::Transform>(a)->position.x == doctest::Approx(0.0f));
    keys.down.insert("D");
    for (int i = 0; i < 4; ++i) (*host)->update(s, t, &keys);
    CHECK(s.world().get<scene::Transform>(a)->position.x == doctest::Approx(4.0f));  // 2 * 0.5 * 4
    CHECK(s.world().get<scene::Transform>(b)->position.x == doctest::Approx(20.0f)); // per-entity speed
    const std::string last_error = (*host)->recent_errors().empty() ? std::string() : (*host)->recent_errors().back();
    INFO(last_error);
    CHECK((*host)->stats().errors == 0);
    auto count = (*host)->eval("return 0"); // host still healthy
    CHECK(count.ok());
    // Exposed variables are editable properties; private ones are hidden from the inspector.
    auto props = (*host)->describe("scripts/mover.vgraph");
    REQUIRE(props.ok());
    REQUIRE(props->size() == 1);
    CHECK((*props)[0].name == "speed");
    CHECK((*props)[0].default_value.as_number() == 2);
    auto flow_props = (*host)->describe("scripts/flow.vgraph");
    REQUIRE(flow_props.ok());
    REQUIRE(flow_props->size() == 1);
    // luau_source: graphs compile, plain scripts pass through, broken graphs report their node.
    auto src = luau_source("scripts/mover.vgraph", serialize_graph(mover_graph()));
    REQUIRE(src.ok());
    CHECK(src->find("function M:update(") != std::string::npos);
    CHECK(luau_source("a.luau", "return {}").value() == "return {}");
    ScriptGraph broken;
    const auto bad = broken.add_node("nope");
    auto err = luau_source("scripts/broken.vgraph", serialize_graph(broken));
    REQUIRE_FALSE(err.ok());
    CHECK(err.error().message.find(std::format("node {}", bad)) != std::string::npos);
}

TEST_CASE("graph: runtime errors name the failing node") {
    GraphDir d;
    ScriptGraph g;
    const auto start = g.add_node("event.start");
    const auto add = g.add_node("math.add");
    g.node(add)->inputs.set("a", "text");
    g.node(add)->inputs.set("b", true);
    const auto log = g.add_node("debug.log");
    g.connect(start, "out", log, "in");
    g.connect(add, "result", log, "message");
    d.write("scripts/bad.vgraph", serialize_graph(g));
    script::register_components();
    Scene s;
    const Entity e = s.create("E");
    s.world().add<ScriptComponent>(e).script = "scripts/bad.vgraph";
    HostOptions o;
    o.assets_root = d.path;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    (*host)->update(s, {}, nullptr);
    REQUIRE_FALSE((*host)->recent_errors().empty());
    const std::string& msg = (*host)->recent_errors().back();
    INFO(msg);
    CHECK(msg.find(std::format("[node {} Log]", log)) != std::string::npos);
    CHECK((*host)->stats().faulted == 1);
}

TEST_CASE("graph: traced hosts count node runs and keep the last error per graph") {
    GraphDir d;
    d.write("scripts/mover.vgraph", serialize_graph(mover_graph()));
    ScriptGraph bad;
    const auto start = bad.add_node("event.start");
    const auto add = bad.add_node("math.add");
    bad.node(add)->inputs.set("a", "text");
    bad.node(add)->inputs.set("b", true);
    const auto log = bad.add_node("debug.log");
    bad.connect(start, "out", log, "in");
    bad.connect(add, "result", log, "message");
    d.write("scripts/bad.vgraph", serialize_graph(bad));
    script::register_components();
    Scene s;
    const Entity a = s.create("A");
    s.world().add<ScriptComponent>(a).script = "scripts/mover.vgraph";
    const Entity b = s.create("B");
    s.world().add<ScriptComponent>(b).script = "scripts/bad.vgraph";
    Keys keys;
    HostOptions o;
    o.assets_root = d.path;
    o.trace_graphs = true;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    gameplay::FrameTime t;
    t.dt = 0.5f;
    // Three frames without D, two with: the event runs 5 times, the branch body twice.
    for (int i = 0; i < 5; ++i) {
        if (i == 3) keys.down.insert("D");
        (*host)->update(s, t, &keys);
    }
    const ScriptGraph g = mover_graph();
    const auto id_of = [&](std::string_view type) {
        for (const auto& n : g.nodes)
            if (n.type == type) return n.id;
        return 0u;
    };
    const auto hits = (*host)->graph_node_hits("scripts/mover.vgraph");
    CHECK(hits.at(id_of("event.update")) == 5);
    CHECK(hits.at(id_of("flow.branch")) == 5);
    CHECK(hits.at(id_of("entity.translate")) == 2);
    CHECK(hits.at(id_of("variable.set")) == 2);
    CHECK_FALSE(hits.contains(id_of("math.multiply"))); // pure nodes are inlined, not traced
    CHECK((*host)->last_graph_error("scripts/mover.vgraph") == std::nullopt);

    const auto err = (*host)->last_graph_error("scripts/bad.vgraph");
    REQUIRE(err);
    CHECK(err->node == log);
    CHECK(err->message.find("[node") != std::string::npos);
    CHECK(err->serial >= 1);
    CHECK((*host)->graph_node_hits("scripts/bad.vgraph").at(start) == 1);

    // Fixing the graph and reloading clears its error.
    bad.node(add)->inputs.set("a", 1);
    bad.node(add)->inputs.set("b", 2);
    d.write("scripts/bad.vgraph", serialize_graph(bad));
    (void)(*host)->reload_changed();
    CHECK((*host)->last_graph_error("scripts/bad.vgraph") == std::nullopt);

    // Untraced hosts record nothing.
    HostOptions plain;
    plain.assets_root = d.path;
    auto quiet = ScriptHost::create(plain);
    REQUIRE(quiet.ok());
    (*quiet)->update(s, t, &keys);
    CHECK((*quiet)->graph_node_hits("scripts/mover.vgraph").empty());
}

// ---- functions, events, latent flow and breakpoints (ADR-0269) ----

namespace {

std::uint32_t node_of(const ScriptGraph& g, std::string_view type) {
    for (const auto& n : g.nodes)
        if (n.type == type) return n.id;
    return 0;
}

// fact(n) = n <= 1 ? 1 : n * fact(n - 1), called from On Start into the exposed variable `result`.
ScriptGraph factorial_graph() {
    ScriptGraph g;
    g.variables.push_back({"result", PinType::Number, json::Value(0), true});
    g.functions.push_back({"fact", "n!", {{"n", PinType::Number, json::Value(1)}}, {{"value", PinType::Number, {}}}});
    const auto entry = g.add_node("function.entry", 0, 400);
    g.node(entry)->config.set("function", "fact");
    const auto le = g.add_node("math.less_equal", 100, 500);
    g.node(le)->inputs.set("b", 1);
    const auto branch = g.add_node("flow.branch", 200, 400);
    const auto ret_one = g.add_node("function.return", 400, 350);
    g.node(ret_one)->config.set("function", "fact");
    g.node(ret_one)->inputs.set("value", 1);
    const auto sub = g.add_node("math.subtract", 300, 550);
    g.node(sub)->inputs.set("b", 1);
    const auto call = g.add_node("function.call", 400, 450);
    g.node(call)->config.set("function", "fact");
    const auto mul = g.add_node("math.multiply", 500, 550);
    const auto ret = g.add_node("function.return", 600, 450);
    g.node(ret)->config.set("function", "fact");
    REQUIRE(g.connect(entry, "out", branch, "in"));
    REQUIRE(g.connect(entry, "n", le, "a"));
    REQUIRE(g.connect(le, "result", branch, "condition"));
    REQUIRE(g.connect(branch, "true", ret_one, "in"));
    REQUIRE(g.connect(branch, "false", call, "in"));
    REQUIRE(g.connect(entry, "n", sub, "a"));
    REQUIRE(g.connect(sub, "result", call, "n"));
    REQUIRE(g.connect(call, "out", ret, "in"));
    REQUIRE(g.connect(entry, "n", mul, "a"));
    REQUIRE(g.connect(call, "value", mul, "b"));
    REQUIRE(g.connect(mul, "result", ret, "value"));
    const auto start = g.add_node("event.start");
    const auto call5 = g.add_node("function.call", 200, 0);
    g.node(call5)->config.set("function", "fact");
    g.node(call5)->inputs.set("n", 5);
    const auto set = g.add_node("variable.set", 400, 0);
    g.node(set)->config.set("variable", "result");
    REQUIRE(g.connect(start, "out", call5, "in"));
    REQUIRE(g.connect(call5, "out", set, "in"));
    REQUIRE(g.connect(call5, "value", set, "value"));
    // Make the result visible to the test: Add Tag "Fact.<result>".
    const auto tag = g.add_node("tag.add", 600, 0);
    const auto get = g.add_node("variable.get", 400, 100);
    g.node(get)->config.set("variable", "result");
    const auto fmt = g.add_node("string.format_number", 500, 100);
    const auto join = g.add_node("string.concat", 600, 100);
    g.node(join)->inputs.set("a", "Fact.");
    REQUIRE(g.connect(set, "out", tag, "in"));
    REQUIRE(g.connect(get, "value", fmt, "value"));
    REQUIRE(g.connect(fmt, "text", join, "b"));
    REQUIRE(g.connect(join, "text", tag, "tag"));
    return g;
}

} // namespace

TEST_CASE("graph: user functions take inputs, return outputs and can recurse") {
    const ScriptGraph g = factorial_graph();
    const CompiledGraph c = compile_graph(g, {.source_name = "scripts/fact.vgraph"});
    INFO(c.error_text());
    REQUIRE(c.ok());
    INFO(c.source);
    CHECK(c.source.find("function M:fact(") != std::string::npos);
    CHECK(c.source.find("do return 1 end") != std::string::npos);
    CHECK(check_syntax(c.source, "fact.vgraph").ok());

    // Functions, comments and breakpoints round-trip and need format version 2; plain graphs stay 1.
    ScriptGraph with_comment = g;
    with_comment.add_comment("Factorial", -20, 380, 700, 260);
    with_comment.node(node_of(g, "function.call"))->breakpoint = true;
    const std::string text = serialize_graph(with_comment);
    auto back = parse_graph(text);
    REQUIRE(back.ok());
    CHECK(serialize_graph(*back) == text);
    CHECK(back->functions.size() == 1);
    CHECK(back->functions[0].inputs[0].default_value.as_number() == 1);
    REQUIRE(back->comments.size() == 1);
    CHECK(back->comments[0].text == "Factorial");
    CHECK(back->comments[0].width == doctest::Approx(700));
    CHECK(text.find("\"version\": 2") != std::string::npos);
    CHECK(serialize_graph(mover_graph()).find("\"version\": 1") != std::string::npos);
    // A comment id never collides with node ids.
    CHECK(back->add_node("debug.log") != back->comments[0].id);

    // Runs in the host: 5! = 120.
    GraphDir d;
    d.write("scripts/fact.vgraph", serialize_graph(g));
    script::register_components();
    Scene s;
    const Entity e = s.create("E");
    s.world().add<ScriptComponent>(e).script = "scripts/fact.vgraph";
    HostOptions o;
    o.assets_root = d.path;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    (*host)->update(s, {}, nullptr);
    INFO(((*host)->recent_errors().empty() ? std::string() : (*host)->recent_errors().back()));
    CHECK((*host)->stats().errors == 0);
    CHECK(gameplay::has_tag(s, e, "Fact.120"));
}

TEST_CASE("graph: function-local variables are fresh on every call and stay inside their function") {
    // sum_to(n): local acc = 0; for i = 1..n: acc = acc + i; return acc. On Start tags "Sum.<sum_to(4)>".
    ScriptGraph g;
    GraphFunction f{"sum_to", "", {{"n", PinType::Number, json::Value(1)}}, {{"total", PinType::Number, {}}}};
    f.locals.push_back({"acc", PinType::Number, json::Value(0), false});
    g.functions.push_back(f);
    const auto entry = g.add_node("function.entry");
    g.node(entry)->config.set("function", "sum_to");
    const auto loop = g.add_node("flow.for_range");
    REQUIRE(g.connect(entry, "out", loop, "in"));
    REQUIRE(g.connect(entry, "n", loop, "last"));
    const auto get = g.add_node("variable.get");
    g.node(get)->config.set("variable", "acc");
    const auto add = g.add_node("math.add");
    REQUIRE(g.connect(get, "value", add, "a"));
    REQUIRE(g.connect(loop, "index", add, "b"));
    const auto set = g.add_node("variable.set");
    g.node(set)->config.set("variable", "acc");
    REQUIRE(g.connect(loop, "body", set, "in"));
    REQUIRE(g.connect(add, "result", set, "value"));
    const auto ret = g.add_node("function.return");
    g.node(ret)->config.set("function", "sum_to");
    const auto get2 = g.add_node("variable.get");
    g.node(get2)->config.set("variable", "acc");
    REQUIRE(g.connect(loop, "completed", ret, "in"));
    REQUIRE(g.connect(get2, "value", ret, "total"));
    // On Start: call twice (a second call must start from acc = 0 again), tag with the second result.
    const auto start = g.add_node("event.start");
    const auto c1 = g.add_node("function.call");
    g.node(c1)->config.set("function", "sum_to");
    g.node(c1)->inputs.set("n", json::Value(10));
    const auto c2 = g.add_node("function.call");
    g.node(c2)->config.set("function", "sum_to");
    g.node(c2)->inputs.set("n", json::Value(4));
    const auto concat = g.add_node("string.concat");
    g.node(concat)->inputs.set("a", json::Value("Sum."));
    const auto tag = g.add_node("tag.add");
    REQUIRE(g.connect(start, "out", c1, "in"));
    REQUIRE(g.connect(c1, "out", c2, "in"));
    REQUIRE(g.connect(c2, "out", tag, "in"));
    REQUIRE(g.connect(c2, "total", concat, "b"));
    REQUIRE(g.connect(concat, "text", tag, "tag"));
    const CompiledGraph c = compile_graph(g, {.source_name = "scripts/sum.vgraph"});
    INFO(c.error_text());
    INFO(c.source);
    REQUIRE(c.ok());
    CHECK(c.source.find("local l_acc = 0") != std::string::npos);
    CHECK(c.source.find("self.acc") == std::string::npos); // never stored on the instance

    // Locals round-trip.
    const std::string text = serialize_graph(g);
    auto back = parse_graph(text);
    REQUIRE(back.ok());
    REQUIRE(back->functions[0].locals.size() == 1);
    CHECK(back->functions[0].locals[0].name == "acc");
    CHECK(serialize_graph(*back) == text);

    GraphDir d;
    d.write("scripts/sum.vgraph", text);
    script::register_components();
    Scene s;
    const Entity e = s.create("E");
    s.world().add<ScriptComponent>(e).script = "scripts/sum.vgraph";
    HostOptions o;
    o.assets_root = d.path;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    (*host)->update(s, {}, nullptr);
    INFO(((*host)->recent_errors().empty() ? std::string() : (*host)->recent_errors().back()));
    CHECK((*host)->stats().errors == 0);
    CHECK(gameplay::has_tag(s, e, "Sum.10")); // 1+2+3+4, not 55+10

    // Using the local outside its function is an error on that node; bad local names are errors.
    ScriptGraph bad = g;
    const auto outside = bad.add_node("variable.get");
    bad.node(outside)->config.set("variable", "acc");
    REQUIRE(bad.connect(outside, "value", concat, "b"));
    CHECK(has_error(compile_graph(bad).diagnostics, outside, "local variable of function 'sum_to'"));
    ScriptGraph names = g;
    names.functions[0].locals.push_back({"acc", PinType::Number, json::Value(0), false});
    names.functions[0].locals.push_back({"2bad", PinType::Number, json::Value(0), false});
    const auto cn = compile_graph(names);
    CHECK(has_error(cn.diagnostics, 0, "local variable 'acc' is declared twice"));
    CHECK(has_error(cn.diagnostics, 0, "local variable name '2bad'"));
}

TEST_CASE("graph: function, event and flow errors are reported on their nodes") {
    {
        ScriptGraph g;
        const auto start = g.add_node("event.start");
        g.functions.push_back({"f", "", {}, {}});
        const auto ret = g.add_node("function.return");
        g.node(ret)->config.set("function", "f");
        REQUIRE(g.connect(start, "out", ret, "in"));
        CHECK(has_error(compile_graph(g).diagnostics, ret, "only be used inside a function"));
        const auto call = g.add_node("function.call");
        g.node(call)->config.set("function", "missing");
        const auto call2 = g.add_node("function.call");
        g.node(call2)->config.set("function", "f"); // f has no entry
        const auto c = compile_graph(g);
        CHECK(has_error(c.diagnostics, call, "unknown function 'missing'"));
        CHECK(has_error(c.diagnostics, call2, "has no Function node"));
    }
    {
        ScriptGraph g;
        g.variables.push_back({"speed", PinType::Number, json::Value(1), true});
        g.functions.push_back({"speed", "", {}, {}});
        g.functions.push_back({"update", "", {}, {}});
        g.functions.push_back({"ok_fn", "", {{"out", PinType::Number, {}}}, {}});
        g.functions.push_back({"ok_fn", "", {}, {}});
        const auto c = compile_graph(g);
        CHECK(has_error(c.diagnostics, 0, "same name as a variable"));
        CHECK(has_error(c.diagnostics, 0, "function name 'update'"));
        CHECK(has_error(c.diagnostics, 0, "'out' is not a valid input or output name"));
        CHECK(has_error(c.diagnostics, 0, "declared twice"));
    }
    {
        ScriptGraph g;
        g.functions.push_back({"f", "", {}, {}});
        const auto e1 = g.add_node("function.entry");
        g.node(e1)->config.set("function", "f");
        const auto e2 = g.add_node("function.entry");
        g.node(e2)->config.set("function", "f");
        const auto ev1 = g.add_node("event.custom");
        g.node(ev1)->config.set("event", "hit");
        const auto ev2 = g.add_node("event.custom");
        g.node(ev2)->config.set("event", "hit");
        const auto ev3 = g.add_node("event.custom");
        g.node(ev3)->config.set("event", "vg.delay.1");
        const auto c = compile_graph(g);
        CHECK(has_error(c.diagnostics, e2, "more than one Function node"));
        CHECK(has_error(c.diagnostics, ev2, "appears more than once"));
        CHECK(has_error(c.diagnostics, ev3, "reserved"));
    }
    {
        // The completed path of a Delay runs later, so it cannot read the event's dt.
        ScriptGraph g;
        const auto upd = g.add_node("event.update");
        const auto delay = g.add_node("flow.delay");
        const auto log = g.add_node("debug.log");
        REQUIRE(g.connect(upd, "out", delay, "in"));
        REQUIRE(g.connect(delay, "completed", log, "in"));
        REQUIRE(g.connect(upd, "dt", log, "message"));
        const auto c = compile_graph(g);
        CHECK(has_error(c.diagnostics, log, "does not run in the same event"));
    }
}

TEST_CASE("graph: On Event, Send Event, Delay, While, Flip Flop and Select run in a simulation") {
    // Sender: On Start -> Send Event "ping" (payload 7, broadcast) -> Delay 0.5 s -> Send Event "late".
    ScriptGraph sender;
    {
        const auto start = sender.add_node("event.start");
        const auto send = sender.add_node("event.emit");
        sender.node(send)->inputs.set("event", "ping");
        sender.node(send)->inputs.set("payload", 7);
        const auto delay = sender.add_node("flow.delay");
        sender.node(delay)->inputs.set("seconds", 0.5);
        const auto late = sender.add_node("event.emit");
        sender.node(late)->inputs.set("event", "late");
        REQUIRE(sender.connect(start, "out", send, "in"));
        REQUIRE(sender.connect(send, "out", delay, "in"));
        REQUIRE(sender.connect(delay, "completed", late, "in"));
    }
    // Receiver: On Event "ping" -> While (i < payload) { i += 1 } -> Flip Flop -> A: Add Tag Got.A;
    //           On Event "late" -> Add Tag (Select(flag, "Late.Yes", "Late.No")).
    ScriptGraph receiver;
    {
        receiver.variables.push_back({"i", PinType::Number, json::Value(0), true});
        const auto ping = receiver.add_node("event.custom");
        receiver.node(ping)->config.set("event", "ping");
        const auto loop = receiver.add_node("flow.while");
        const auto get_i = receiver.add_node("variable.get");
        receiver.node(get_i)->config.set("variable", "i");
        const auto less = receiver.add_node("math.less");
        const auto get_i2 = receiver.add_node("variable.get");
        receiver.node(get_i2)->config.set("variable", "i");
        const auto inc = receiver.add_node("math.add");
        receiver.node(inc)->inputs.set("b", 1);
        const auto set_i = receiver.add_node("variable.set");
        receiver.node(set_i)->config.set("variable", "i");
        const auto flip = receiver.add_node("flow.flip_flop");
        const auto tag_a = receiver.add_node("tag.add");
        receiver.node(tag_a)->inputs.set("tag", "Got.A");
        const auto tag_b = receiver.add_node("tag.add");
        receiver.node(tag_b)->inputs.set("tag", "Got.B");
        const auto count = receiver.add_node("string.format_number");
        const auto tag_n = receiver.add_node("tag.add");
        const auto join = receiver.add_node("string.concat");
        receiver.node(join)->inputs.set("a", "Count.");
        REQUIRE(receiver.connect(ping, "out", loop, "in"));
        REQUIRE(receiver.connect(get_i, "value", less, "a"));
        REQUIRE(receiver.connect(ping, "payload", less, "b"));
        REQUIRE(receiver.connect(less, "result", loop, "condition"));
        REQUIRE(receiver.connect(loop, "body", set_i, "in"));
        REQUIRE(receiver.connect(get_i2, "value", inc, "a"));
        REQUIRE(receiver.connect(inc, "result", set_i, "value"));
        REQUIRE(receiver.connect(loop, "completed", flip, "in"));
        REQUIRE(receiver.connect(flip, "a", tag_a, "in"));
        REQUIRE(receiver.connect(flip, "b", tag_b, "in"));
        REQUIRE(receiver.connect(tag_a, "out", tag_n, "in"));
        const auto get_i3 = receiver.add_node("variable.get");
        receiver.node(get_i3)->config.set("variable", "i");
        REQUIRE(receiver.connect(get_i3, "value", count, "value"));
        REQUIRE(receiver.connect(count, "text", join, "b"));
        REQUIRE(receiver.connect(join, "text", tag_n, "tag"));
        const auto late = receiver.add_node("event.custom");
        receiver.node(late)->config.set("event", "late");
        const auto sel = receiver.add_node("flow.select");
        receiver.node(sel)->inputs.set("a", "Late.Yes");
        receiver.node(sel)->inputs.set("b", "Late.No");
        const auto has = receiver.add_node("tag.has");
        receiver.node(has)->inputs.set("tag", "Got.A");
        const auto tag_late = receiver.add_node("tag.add");
        REQUIRE(receiver.connect(late, "out", tag_late, "in"));
        REQUIRE(receiver.connect(has, "has", sel, "condition"));
        REQUIRE(receiver.connect(sel, "result", tag_late, "tag"));
    }
    const auto cs = compile_graph(sender, {.source_name = "s"});
    const auto cr = compile_graph(receiver, {.source_name = "r"});
    INFO(cs.error_text() << cr.error_text());
    REQUIRE(cs.ok());
    REQUIRE(cr.ok());
    INFO(cs.source << "\n----\n" << cr.source);
    CHECK(cs.source.find("function M:on_event(") != std::string::npos);

    GraphDir d;
    d.write("scripts/sender.vgraph", serialize_graph(sender));
    d.write("scripts/receiver.vgraph", serialize_graph(receiver));
    script::register_components();
    HostOptions o;
    o.assets_root = d.path;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    gameplay::Simulation sim;
    gameplay::add_builtin_systems(sim);
    script::add_script_systems(sim, **host);
    Scene s;
    const Entity se = s.create("Sender");
    s.world().add<ScriptComponent>(se).script = "scripts/sender.vgraph";
    const Entity re = s.create("Receiver");
    s.world().add<ScriptComponent>(re).script = "scripts/receiver.vgraph";
    for (int i = 0; i < 10; ++i) sim.tick(s, 1.0f / 60);
    INFO(((*host)->recent_errors().empty() ? std::string() : (*host)->recent_errors().back()));
    CHECK((*host)->stats().errors == 0);
    CHECK(gameplay::has_tag(s, re, "Got.A"));
    CHECK_FALSE(gameplay::has_tag(s, re, "Got.B"));
    CHECK(gameplay::has_tag(s, re, "Count.7")); // the While loop ran until i reached the payload
    CHECK_FALSE(gameplay::has_tag(s, re, "Late.Yes")); // Delay has not finished yet
    for (int i = 0; i < 40; ++i) sim.tick(s, 1.0f / 60);
    CHECK(gameplay::has_tag(s, re, "Late.Yes"));
    CHECK_FALSE(gameplay::has_tag(s, re, "Late.No"));
}

TEST_CASE("graph: breakpoints map to generated lines and debugger locals map to pins") {
    ScriptGraph g = mover_graph();
    const auto move = node_of(g, "entity.translate");
    const auto set = node_of(g, "variable.set");
    g.node(move)->breakpoint = true;
    g.node(set)->breakpoint = true;
    for (const bool trace : {false, true}) {
        const CompiledGraph c = compile_graph(g, {.source_name = "scripts/mover.vgraph", .trace = trace});
        REQUIRE(c.ok());
        const auto lines = c.breakpoint_lines(g);
        REQUIRE(lines.size() == 2);
        CHECK(c.node_at_line(lines[0]) == move);
        CHECK(c.node_at_line(lines[1]) == set);
        CHECK(c.first_line_of(999) == 0);
    }
    std::uint32_t node = 0;
    std::string pin;
    REQUIRE(pin_of_local("n12_hit_distance", node, pin));
    CHECK(node == 12);
    CHECK(pin == "hit_distance");
    CHECK_FALSE(pin_of_local("self", node, pin));
    CHECK_FALSE(pin_of_local("n_x", node, pin));
    CHECK_FALSE(pin_of_local("n12", node, pin));
    CHECK_FALSE(pin_of_local("n99999999999_x", node, pin));
}

TEST_CASE("graph: Switch, Gate, Cooldown, Break, step, Sequence outputs and Reroute (ADR-0360)") {
    // Pins follow the node's configuration.
    {
        ScriptGraph g;
        const auto seq = g.add_node("flow.sequence");
        CHECK(g.output_pins(*g.node(seq)).size() == 3);
        g.node(seq)->config.set("outputs", 5);
        CHECK(g.output_pins(*g.node(seq)).size() == 5);
        g.node(seq)->config.set("outputs", 99);
        CHECK(g.output_pins(*g.node(seq)).size() == static_cast<std::size_t>(kMaxSequenceOutputs));
        const auto sw = g.add_node("flow.switch_string");
        g.node(sw)->config.set("cases", json::Value(json::Array{json::Value("red"), json::Value("blue")}));
        const auto outs = g.output_pins(*g.node(sw));
        REQUIRE(outs.size() == 3);
        CHECK(outs[0].name == "case_0");
        CHECK(outs[0].label == "\"red\"");
        CHECK(outs[2].name == "default");
        // A data reroute takes the type of what feeds it.
        const auto num = g.add_node("const.number");
        const auto knot = g.add_node("value.reroute");
        CHECK(g.output_pins(*g.node(knot))[0].type == PinType::Any);
        REQUIRE(g.connect(num, "value", knot, "value"));
        CHECK(g.output_pins(*g.node(knot))[0].type == PinType::Number);
        const auto log = g.add_node("debug.warn");
        CHECK(g.connect(knot, "value", log, "message"));
        const auto setv = g.add_node("entity.set_visible");
        CHECK_FALSE(g.connect(knot, "value", setv, "visible")); // number into bool, through the knot
    }
    // Break outside a loop and repeated Switch cases are errors.
    {
        ScriptGraph g;
        const auto start = g.add_node("event.start");
        const auto brk = g.add_node("flow.break");
        REQUIRE(g.connect(start, "out", brk, "in"));
        CHECK(has_error(compile_graph(g).diagnostics, brk, "inside the body"));
        ScriptGraph h;
        const auto s2 = h.add_node("event.start");
        const auto sw = h.add_node("flow.switch_int");
        h.node(sw)->config.set("cases", json::Value(json::Array{json::Value(1), json::Value(1)}));
        REQUIRE(h.connect(s2, "out", sw, "in"));
        CHECK(has_error(compile_graph(h).diagnostics, sw, "repeats"));
    }

    // Behaviour in the host: every node writes tags on the entity.
    ScriptGraph g;
    g.variables.push_back({"n", PinType::Number, json::Value(0), false});
    const auto update = g.add_node("event.update");
    const auto seq = g.add_node("flow.sequence");
    g.node(seq)->config.set("outputs", 5);
    REQUIRE(g.connect(update, "out", seq, "in"));
    // then_0: Switch on Text over "b" -> tag Switch.B (through an exec reroute).
    const auto sw = g.add_node("flow.switch_string");
    g.node(sw)->config.set("cases", json::Value(json::Array{json::Value("a"), json::Value("b")}));
    g.node(sw)->inputs.set("value", "b");
    const auto tag_a = g.add_node("tag.add");
    g.node(tag_a)->inputs.set("tag", "Switch.A");
    const auto tag_b = g.add_node("tag.add");
    g.node(tag_b)->inputs.set("tag", "Switch.B");
    const auto tag_def = g.add_node("tag.add");
    g.node(tag_def)->inputs.set("tag", "Switch.Default");
    const auto knot = g.add_node("flow.reroute");
    REQUIRE(g.connect(seq, "then_0", sw, "in"));
    REQUIRE(g.connect(sw, "case_0", tag_a, "in"));
    REQUIRE(g.connect(sw, "case_1", knot, "in"));
    REQUIRE(g.connect(knot, "out", tag_b, "in"));
    REQUIRE(g.connect(sw, "default", tag_def, "in"));
    // then_1: Gate entered every frame, closed by its own exit after counting once.
    const auto gate = g.add_node("flow.gate");
    const auto get_n = g.add_node("variable.get");
    g.node(get_n)->config.set("variable", "n");
    const auto inc = g.add_node("math.add");
    g.node(inc)->inputs.set("b", 1);
    const auto set_n = g.add_node("variable.set");
    g.node(set_n)->config.set("variable", "n");
    REQUIRE(g.connect(seq, "then_1", gate, "enter"));
    REQUIRE(g.connect(gate, "exit", set_n, "in"));
    REQUIRE(g.connect(get_n, "value", inc, "a"));
    REQUIRE(g.connect(inc, "result", set_n, "value"));
    REQUIRE(g.connect(set_n, "out", gate, "close"));
    // then_2: tag Gate.<n> (n stays 1 because the gate closed).
    const auto fmt = g.add_node("string.format_number");
    const auto get_n2 = g.add_node("variable.get");
    g.node(get_n2)->config.set("variable", "n");
    const auto join = g.add_node("string.concat");
    g.node(join)->inputs.set("a", "Gate.");
    const auto tag_gate = g.add_node("tag.add");
    REQUIRE(g.connect(seq, "then_2", tag_gate, "in"));
    REQUIRE(g.connect(get_n2, "value", fmt, "value"));
    REQUIRE(g.connect(fmt, "text", join, "b"));
    REQUIRE(g.connect(join, "text", tag_gate, "tag"));
    // then_3: For Range 10 down to 1 by -3, Break at index 4: tags Loop.10, Loop.7, then stops.
    const auto loop = g.add_node("flow.for_range");
    g.node(loop)->inputs.set("first", 10);
    g.node(loop)->inputs.set("last", 1);
    g.node(loop)->inputs.set("step", -3);
    const auto br = g.add_node("flow.branch");
    const auto eq = g.add_node("math.equal");
    g.node(eq)->inputs.set("b", 4);
    const auto brk = g.add_node("flow.break");
    const auto tag_loop = g.add_node("tag.add");
    const auto fmt2 = g.add_node("string.format_number");
    const auto join2 = g.add_node("string.concat");
    g.node(join2)->inputs.set("a", "Loop.");
    REQUIRE(g.connect(seq, "then_3", loop, "in"));
    REQUIRE(g.connect(loop, "body", br, "in"));
    REQUIRE(g.connect(loop, "index", eq, "a"));
    REQUIRE(g.connect(eq, "result", br, "condition"));
    REQUIRE(g.connect(br, "true", brk, "in"));
    REQUIRE(g.connect(br, "false", tag_loop, "in"));
    REQUIRE(g.connect(loop, "index", fmt2, "value"));
    REQUIRE(g.connect(fmt2, "text", join2, "b"));
    REQUIRE(g.connect(join2, "text", tag_loop, "tag"));
    // then_4: Cooldown of 10 s: out once (Cool.Out), blocked afterwards (Cool.Blocked).
    const auto cool = g.add_node("flow.cooldown");
    g.node(cool)->inputs.set("seconds", 10);
    const auto tag_out = g.add_node("tag.add");
    g.node(tag_out)->inputs.set("tag", "Cool.Out");
    const auto tag_blocked = g.add_node("tag.add");
    g.node(tag_blocked)->inputs.set("tag", "Cool.Blocked");
    REQUIRE(g.connect(seq, "then_4", cool, "in"));
    REQUIRE(g.connect(cool, "out", tag_out, "in"));
    REQUIRE(g.connect(cool, "blocked", tag_blocked, "in"));

    const auto compiled = compile_graph(g, {.source_name = "scripts/flow2.vgraph"});
    INFO(compiled.error_text());
    REQUIRE(compiled.ok());
    INFO(compiled.source);
    CHECK(check_syntax(compiled.source, "flow2").ok());
    CHECK(compiled.source.find("10, 1, (-3) do") != std::string::npos);

    GraphDir d;
    d.write("scripts/flow2.vgraph", serialize_graph(g));
    script::register_components();
    HostOptions o;
    o.assets_root = d.path;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    Scene s;
    const Entity e = s.create("E");
    s.world().add<ScriptComponent>(e).script = "scripts/flow2.vgraph";
    Keys keys;
    gameplay::FrameTime t;
    t.dt = 1.0f / 60.0f;
    for (int i = 0; i < 3; ++i) (*host)->update(s, t, &keys);
    INFO(((*host)->recent_errors().empty() ? std::string() : (*host)->recent_errors().back()));
    CHECK((*host)->stats().errors == 0);
    CHECK(gameplay::has_tag(s, e, "Switch.B"));
    CHECK_FALSE(gameplay::has_tag(s, e, "Switch.A"));
    CHECK_FALSE(gameplay::has_tag(s, e, "Switch.Default"));
    CHECK(gameplay::has_tag(s, e, "Gate.1"));
    CHECK_FALSE(gameplay::has_tag(s, e, "Gate.2"));
    CHECK(gameplay::has_tag(s, e, "Loop.10"));
    CHECK(gameplay::has_tag(s, e, "Loop.7"));
    CHECK_FALSE(gameplay::has_tag(s, e, "Loop.1"));
    CHECK(gameplay::has_tag(s, e, "Cool.Out"));
    CHECK(gameplay::has_tag(s, e, "Cool.Blocked"));
}

TEST_CASE("graph: Math Expression turns a typed formula into one node (ADR-0361)") {
    // Parsing: inputs in order of first use, functions and constants are not inputs.
    auto m = parse_math_expression("a * 2 + sin(b) - a / pi");
    REQUIRE(m.ok());
    CHECK(m.inputs == std::vector<std::string>{"a", "b"});
    CHECK(m.code.find("math.sin({b})") != std::string::npos);
    CHECK(m.code.find("math.pi") != std::string::npos);
    m = parse_math_expression("-x ^ 2");
    REQUIRE(m.ok());
    CHECK(m.code == "(-({x} ^ 2))"); // like Luau: -(x^2)
    CHECK(parse_math_expression("lerp(lo, hi, t) + clamp(v, 0, 1) + min(1, 2, 3) + 1.5e3").ok());
    // Mistakes read like plain sentences, and the typed names stay as pins.
    CHECK(parse_math_expression("").error.find("type a formula") != std::string::npos);
    CHECK(parse_math_expression("a +").error.find("ends too early") != std::string::npos);
    CHECK(parse_math_expression("(a + b").error.find("missing ')'") != std::string::npos);
    CHECK(parse_math_expression("foo(a)").error.find("unknown function 'foo'") != std::string::npos);
    CHECK(parse_math_expression("sin + 1").error.find("needs its value in brackets") != std::string::npos);
    CHECK(parse_math_expression("clamp(a, b)").error.find("clamp takes 3 values") != std::string::npos);
    CHECK(parse_math_expression("a $ b").error.find("unexpected '$'") != std::string::npos);
    CHECK(parse_math_expression("end + 1").error.find("reserved") != std::string::npos);
    CHECK(parse_math_expression("a b").error.find("unexpected 'b'") != std::string::npos);
    const auto broken = parse_math_expression("speed * dt +");
    CHECK_FALSE(broken.ok());
    CHECK(broken.inputs == std::vector<std::string>{"speed", "dt"});
    std::string many;
    for (int i = 0; i < 17; ++i) many += std::format("{}v{}", i ? " + " : "", i);
    CHECK(parse_math_expression(many).error.find("at most 16") != std::string::npos);

    // Pins follow the formula; the default is a + b.
    ScriptGraph g;
    const auto start = g.add_node("event.start");
    const auto ex = g.add_node("math.expression");
    CHECK(g.input_pins(*g.node(ex)).size() == 2);
    g.node(ex)->config.set("expression", "a * 2 + pow(b, 2) - clamp(c, 0, 1) + frac(d) + lerp(0, 10, 0.5)");
    const auto ins = g.input_pins(*g.node(ex));
    REQUIRE(ins.size() == 4);
    CHECK(ins[2].name == "c");
    CHECK(ins[2].type == PinType::Number);
    g.node(ex)->inputs.set("a", 5);
    g.node(ex)->inputs.set("b", 3);
    g.node(ex)->inputs.set("c", 7);
    g.node(ex)->inputs.set("d", 2.25);
    // 10 + 9 - 1 + 0.25 + 5 = 23.25
    const auto eq = g.add_node("math.equal");
    REQUIRE(g.connect(ex, "result", eq, "a"));
    g.node(eq)->inputs.set("b", 23.25);
    const auto br = g.add_node("flow.branch");
    REQUIRE(g.connect(start, "out", br, "in"));
    REQUIRE(g.connect(eq, "result", br, "condition"));
    const auto tag_ok = g.add_node("tag.add");
    g.node(tag_ok)->inputs.set("tag", "Expr.OK");
    REQUIRE(g.connect(br, "true", tag_ok, "in"));
    const auto compiled = compile_graph(g, {.source_name = "scripts/expr.vgraph"});
    INFO(compiled.error_text());
    REQUIRE(compiled.ok());
    INFO(compiled.source);
    CHECK(check_syntax(compiled.source, "expr").ok());

    // A broken formula is an error on the node.
    ScriptGraph bad = g;
    bad.node(ex)->config.set("expression", "a + (");
    CHECK(has_error(compile_graph(bad).diagnostics, ex, "Math Expression"));

    GraphDir d;
    d.write("scripts/expr.vgraph", serialize_graph(g));
    script::register_components();
    HostOptions o;
    o.assets_root = d.path;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    Scene s;
    const Entity e = s.create("E");
    s.world().add<ScriptComponent>(e).script = "scripts/expr.vgraph";
    Keys keys;
    gameplay::FrameTime t;
    t.dt = 1.0f / 60.0f;
    for (int i = 0; i < 2; ++i) (*host)->update(s, t, &keys);
    INFO(((*host)->recent_errors().empty() ? std::string() : (*host)->recent_errors().back()));
    CHECK((*host)->stats().errors == 0);
    CHECK(gameplay::has_tag(s, e, "Expr.OK"));
}

TEST_CASE("graph: Find Cover and Find Point Away run environment queries (ADR-0460)") {
    GraphDir d;
    // On Update -> Do Once -> Find Cover (from a position behind a wall) -> Branch(found) -> Set Position.
    const auto make = [](const char* query, json::Value from) {
        ScriptGraph g;
        const auto update = g.add_node("event.update");
        const auto once = g.add_node("flow.do_once");
        const auto find = g.add_node(query);
        g.node(find)->inputs.set("from", std::move(from));
        g.node(find)->inputs.set("radius", 5);
        const auto branch = g.add_node("flow.branch");
        const auto move = g.add_node("entity.set_position");
        REQUIRE(g.connect(update, "out", once, "in"));
        REQUIRE(g.connect(once, "out", find, "in"));
        REQUIRE(g.connect(find, "out", branch, "in"));
        REQUIRE(g.connect(find, "found", branch, "condition"));
        REQUIRE(g.connect(branch, "true", move, "in"));
        REQUIRE(g.connect(find, "point", move, "position"));
        return g;
    };
    json::Value enemy = json::Value::array();
    for (float c : {0.0f, 0.0f, 10.0f}) enemy.push(c);
    d.write("scripts/cover.vgraph", serialize_graph(make("ai.find_cover", enemy)));
    d.write("scripts/flee.vgraph", serialize_graph(make("ai.find_point_away", enemy)));

    script::register_components();
    auto world = physics::PhysicsWorld::create({});
    REQUIRE(world.ok());
    HostOptions o;
    o.assets_root = d.path;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    gameplay::Simulation sim(1.0f / 50.0f);
    physics::add_physics_systems(sim, *world.value());
    ai::AiSystem brain;
    ai::add_ai_systems(sim, brain);
    script::add_script_systems(sim, **host);
    Scene s;
    const Entity wall = s.create("Wall");
    s.world().get<scene::Transform>(wall)->position = {0, 1.5f, 4};
    physics::ColliderComponent box;
    box.size = {3, 3, 0.5f};
    s.world().add<physics::ColliderComponent>(wall, box);
    const Entity hider = s.create("Hider");
    s.world().get<scene::Transform>(hider)->position = {0, 0, 6}; // in the open, in front of the wall
    s.world().add<ScriptComponent>(hider).script = "scripts/cover.vgraph";
    const Entity runner = s.create("Runner");
    s.world().get<scene::Transform>(runner)->position = {0, 0, 7};
    s.world().add<ScriptComponent>(runner).script = "scripts/flee.vgraph";
    for (int i = 0; i < 4; ++i) sim.tick(s, 1.0f / 50.0f);
    for (const auto& err : (*host)->recent_errors()) MESSAGE(err);
    CHECK((*host)->stats().errors == 0);
    // The hider moved behind the wall (z below 4); the runner moved away from the enemy.
    const math::Vec3 h = s.world().get<scene::Transform>(hider)->position;
    CHECK(h.z < 4.0f);
    CHECK(std::fabs(h.x) < 1.6f);
    const math::Vec3 r = s.world().get<scene::Transform>(runner)->position;
    CHECK(r.z < 2.5f); // close to 5 m back from z = 7 (the outer ring is offset half a step)
    CHECK(math::length(r - math::Vec3{0, 0, 10}) > 7.5f);
}

namespace {
// A long chain: On Update -> `steps` x (Set count = count + 1), each step 3 nodes.
ScriptGraph chain_graph(int steps) {
    ScriptGraph g;
    g.variables.push_back({"count", PinType::Number, json::Value(0), true});
    std::uint32_t prev = g.add_node("event.update");
    for (int i = 0; i < steps; ++i) {
        const auto get = g.add_node("variable.get");
        g.node(get)->config.set("variable", "count");
        const auto add = g.add_node("math.add");
        g.node(add)->inputs.set("b", 1);
        const auto set = g.add_node("variable.set");
        g.node(set)->config.set("variable", "count");
        REQUIRE(g.connect(prev, "out", set, "in"));
        REQUIRE(g.connect(get, "value", add, "a"));
        REQUIRE(g.connect(add, "result", set, "value"));
        prev = set;
    }
    return g;
}
double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}
} // namespace

// ADR-0483: emitting an exec chain recursed once per statement, so a 1000-statement chain
// overflowed MSVC Debug's 1 MB stack. Straight-line chains now loop; this compiles a
// 10000-statement chain on a thread with a 512 KB stack (POSIX; Windows uses the main stack).
TEST_CASE("graph: very long exec chains compile without deep recursion") {
    struct Job {
        ScriptGraph g;
        bool ok = false;
        std::size_t lines = 0;
        static void* run(void* p) {
            auto* j = static_cast<Job*>(p);
            const CompiledGraph c = compile_graph(j->g, {.source_name = "long.vgraph"});
            const auto diags = validate_graph(j->g);
            j->ok = c.ok() && std::none_of(diags.begin(), diags.end(), [](const GraphDiagnostic& d) { return d.severity == GraphDiagnostic::Severity::Error; });
            j->lines = static_cast<std::size_t>(std::count(c.source.begin(), c.source.end(), '\n'));
            return nullptr;
        }
    };
    Job job{chain_graph(10000)};
#if !defined(_WIN32)
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_t t;
    REQUIRE(pthread_create(&t, &attr, &Job::run, &job) == 0);
    pthread_join(t, nullptr);
    pthread_attr_destroy(&attr);
#else
    Job::run(&job);
#endif
    CHECK(job.ok);
    CHECK(job.lines > 10000); // one assignment per statement
}

// Performance budget for large graphs (ADR-0474). The gates are loose so Debug and sanitizer
// builds pass; the Release numbers are recorded in docs/KNOWN_LIMITATIONS.md. The scaling check
// catches quadratic work in validation or compilation.
TEST_CASE("graph: large graphs validate, compile, load and run within budget") {
    struct Timing {
        double validate, compile, round_trip;
    };
    auto measure = [](int steps) {
        const ScriptGraph g = chain_graph(steps);
        auto t0 = std::chrono::steady_clock::now();
        const auto diags = validate_graph(g);
        const double v = ms_since(t0);
        CHECK(std::none_of(diags.begin(), diags.end(), [](const GraphDiagnostic& d) { return d.severity == GraphDiagnostic::Severity::Error; }));
        t0 = std::chrono::steady_clock::now();
        const CompiledGraph c = compile_graph(g, {.source_name = "big.vgraph"});
        const double cm = ms_since(t0);
        REQUIRE(c.ok());
        t0 = std::chrono::steady_clock::now();
        auto back = parse_graph(serialize_graph(g));
        const double rt = ms_since(t0);
        REQUIRE(back.ok());
        CHECK(back->nodes.size() == g.nodes.size());
        return Timing{v, cm, rt};
    };
    // Best of three per size: one scheduler hiccup on a shared CI runner inflated a single
    // 3001-node validation to 8.5x the small graph on macOS.
    const auto best = [&](int steps) {
        Timing t = measure(steps);
        for (int i = 0; i < 2; ++i) {
            const Timing u = measure(steps);
            t = {std::min(t.validate, u.validate), std::min(t.compile, u.compile), std::min(t.round_trip, u.round_trip)};
        }
        return t;
    };
    const Timing small = best(250);  // 751 nodes
    const Timing large = best(1000); // 3001 nodes
    if (std::getenv("GAMUT_GRAPH_SCALE")) { // optional: a 12001-node graph
        const Timing h = measure(4000);
        MESSAGE("12001 nodes: validate " << h.validate << " ms, compile " << h.compile << " ms, save+load " << h.round_trip << " ms");
    }
    MESSAGE("751 nodes: validate " << small.validate << " ms, compile " << small.compile << " ms, save+load " << small.round_trip << " ms");
    MESSAGE("3001 nodes: validate " << large.validate << " ms, compile " << large.compile << " ms, save+load " << large.round_trip << " ms");
    CHECK(large.validate < 2000.0);
    CHECK(large.compile < 2000.0);
    CHECK(large.round_trip < 2000.0);
    // 4x the nodes must not cost more than 12x the time (linear or n log n; quadratic is 16x).
    // Before ADR-0474 collect_reach scanned every exec link per node and took ~13x on top of that.
    // The small-graph time is floored at 1 ms so timer noise on tiny numbers cannot fail it.
    CHECK(large.compile < 12.0 * std::max(small.compile, 1.0));
    CHECK(large.validate < 12.0 * std::max(small.validate, 1.0));

    // Running: 100 entities each run the 3001-node graph's 1000 statements per update.
    GraphDir d;
    d.write("scripts/big.vgraph", serialize_graph(chain_graph(1000)));
    script::register_components();
    Scene s;
    std::vector<Entity> es;
    for (int i = 0; i < 100; ++i) {
        es.push_back(s.create("E" + std::to_string(i)));
        s.world().add<ScriptComponent>(es.back()).script = "scripts/big.vgraph";
    }
    HostOptions o;
    o.assets_root = d.path;
    auto host = ScriptHost::create(o);
    REQUIRE(host.ok());
    gameplay::FrameTime t;
    t.dt = 1.0f / 60.0f;
    auto t0 = std::chrono::steady_clock::now();
    (*host)->update(s, t, nullptr); // loads, compiles, starts
    const double first = ms_since(t0);
    constexpr int kFrames = 20;
    t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < kFrames; ++f) (*host)->update(s, t, nullptr);
    const double per_frame = ms_since(t0) / kFrames;
    MESSAGE("100 entities x 1000 graph statements: first update " << first << " ms, then " << per_frame << " ms per update");
    CHECK((*host)->stats().errors == 0);
    auto count = (*host)->eval("return 0");
    CHECK(count.ok());
    GAMUT_CHECK_BUDGET(per_frame, 1000.0);
}
