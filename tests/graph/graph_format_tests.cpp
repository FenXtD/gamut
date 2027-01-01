// SPDX-License-Identifier: Apache-2.0
// The node-graph document model on its own (engine/graph: no Luau, no GPU): format versions,
// pin type names and link rules, and how damaged or hand-edited files are handled. Execution of
// compiled graphs is covered by tests/script/graph_tests.cpp, material code generation by
// tests/render/gpu_material_graph_tests.cpp.
#include "doctest.h"
#include "gamut/graph/graph.hpp"
#include "gamut/graph/material_graph.hpp"

#include <ostream>
#include <sstream>
#include <string>

using namespace gamut;
using graph::GraphDomain;
using graph::PinType;
using graph::ScriptGraph;

namespace {

bool has_error(const std::vector<graph::GraphDiagnostic>& d, std::uint32_t node, std::string_view text) {
    for (const auto& x : d)
        if (x.severity == graph::GraphDiagnostic::Severity::Error && (node == 0 || x.node == node) &&
            x.message.find(text) != std::string::npos)
            return true;
    return false;
}

std::string doc_with(std::string_view body) {
    return std::string(R"({"format": "gamut.graph", "version": 1, )") + std::string(body) + "}";
}

} // namespace

TEST_CASE("graph format: version 1 unless functions, comments or breakpoints are used") {
    ScriptGraph g;
    const auto start = g.add_node("event.start");
    const auto log = g.add_node("debug.log");
    REQUIRE(g.connect(start, "out", log, "in"));
    CHECK(g.required_version() == 1);
    CHECK(graph::graph_to_json(g)["version"].as_int() == 1);

    SUBCASE("a breakpoint needs version 2") { g.node(log)->breakpoint = true; }
    SUBCASE("a comment frame needs version 2") { (void)g.add_comment("Notes", 0, 0, 100, 100); }
    SUBCASE("a function needs version 2") {
        graph::GraphFunction f;
        f.name = "helper";
        g.functions.push_back(f);
    }
    CHECK(g.required_version() == 2);
    const std::string text = graph::serialize_graph(g);
    auto back = graph::parse_graph(text);
    REQUIRE(back.ok());
    CHECK(back->required_version() == 2);
    CHECK(graph::serialize_graph(*back) == text);
}

TEST_CASE("graph format: unknown versions, formats and domains are refused with a reason") {
    auto newer = graph::parse_graph(R"({"format": "gamut.graph", "version": 3})");
    REQUIRE_FALSE(newer.ok());
    CHECK(newer.error().code == ErrorCode::VersionMismatch);
    CHECK(newer.error().message.find("3") != std::string::npos);

    CHECK(graph::parse_graph(R"({"format": "gamut.graph", "version": 0})").error().code == ErrorCode::VersionMismatch);
    CHECK(graph::parse_graph(R"({"format": "gamut.graph"})").error().code == ErrorCode::VersionMismatch);
    CHECK(graph::parse_graph(R"({"format": "gamut.scene", "version": 1})").error().code == ErrorCode::ParseError);
    CHECK(graph::parse_graph(R"([1, 2, 3])").error().code == ErrorCode::ParseError);
    CHECK_FALSE(graph::parse_graph("{ not json").ok());

    auto domain = graph::parse_graph(doc_with(R"("domain": "audio")"));
    REQUIRE_FALSE(domain.ok());
    CHECK(domain.error().message.find("audio") != std::string::npos);
    auto material = graph::parse_graph(doc_with(R"("domain": "material")"));
    REQUIRE(material.ok());
    CHECK(material->domain == GraphDomain::Material);
    // An empty document is a valid empty script graph.
    auto empty = graph::parse_graph(doc_with(R"("nodes": [])"));
    REQUIRE(empty.ok());
    CHECK(empty->domain == GraphDomain::Script);
    CHECK(empty->nodes.empty());
}

TEST_CASE("graph format: pin type names round-trip and link rules follow the domain") {
    const PinType all[] = {PinType::Exec,   PinType::Any,    PinType::Number, PinType::Bool, PinType::String,
                           PinType::Vector, PinType::Entity, PinType::Vec2,   PinType::Vec4, PinType::Points};
    for (PinType t : all) {
        PinType back = PinType::Any;
        CAPTURE(graph::pin_type_name(t));
        REQUIRE(graph::parse_pin_type(graph::pin_type_name(t), back));
        CHECK(back == t);
    }
    PinType unchanged = PinType::Bool;
    CHECK_FALSE(graph::parse_pin_type("float3", unchanged));
    CHECK_FALSE(graph::parse_pin_type("", unchanged));
    CHECK(unchanged == PinType::Bool);

    for (PinType a : all)
        for (PinType b : all) {
            CAPTURE(graph::pin_type_name(a));
            CAPTURE(graph::pin_type_name(b));
            const bool script = graph::pin_types_compatible(a, b, GraphDomain::Script);
            const bool material = graph::pin_types_compatible(a, b, GraphDomain::Material);
            // Execution wires only ever join execution pins.
            if (a == PinType::Exec || b == PinType::Exec) {
                CHECK(script == (a == b));
                CHECK(material == (a == b));
                continue;
            }
            CHECK(script == (a == b || a == PinType::Any || b == PinType::Any));
            const auto numeric = [](PinType t) {
                return t == PinType::Any || t == PinType::Number || t == PinType::Vec2 || t == PinType::Vector || t == PinType::Vec4;
            };
            CHECK(material == (a == b || (numeric(a) && numeric(b))));
        }
    // A variable whose type is unknown in the file loads as Any instead of failing.
    auto g = graph::parse_graph(doc_with(R"("variables": [{"name": "speed", "type": "quaternion", "default": 1}])"));
    REQUIRE(g.ok());
    REQUIRE(g->variable("speed") != nullptr);
    CHECK(g->variable("speed")->type == PinType::Any);
}

TEST_CASE("graph format: connect refuses wrong types and missing pins and keeps one link per input") {
    ScriptGraph g;
    const auto start = g.add_node("event.start");
    const auto log = g.add_node("debug.log");
    const auto add = g.add_node("math.add");
    CHECK_FALSE(g.connect(start, "out", log, "message"));     // exec into data
    CHECK_FALSE(g.connect(start, "nope", log, "in"));        // no such output
    CHECK_FALSE(g.connect(start, "out", 999, "in"));        // no such node
    CHECK_FALSE(g.connect(add, "result", log, "in"));        // data into exec
    REQUIRE(g.connect(add, "result", log, "message"));         // number into any
    const auto add2 = g.add_node("math.add");
    REQUIRE(g.connect(add2, "result", log, "message"));        // replaces the first link
    std::size_t into_message = 0;
    for (const auto& l : g.links) into_message += l.to_node == log && l.to_pin == "message";
    CHECK(into_message == 1);
    g.remove_node(add2);
    CHECK(g.links.empty());

    // Ids keep growing past removed nodes and comment frames share the id space.
    const auto c = g.add_comment("frame", 0, 0, 50, 50);
    const auto n = g.add_node("math.add");
    CHECK(c > add2);
    CHECK(n > c);
}

TEST_CASE("graph format: damaged files load or fail without crashing and validation names the problem") {
    SUBCASE("node ids must be positive 32-bit numbers") {
        CHECK_FALSE(graph::parse_graph(doc_with(R"("nodes": [{"id": 0, "type": "event.start"}])")).ok());
        CHECK_FALSE(graph::parse_graph(doc_with(R"("nodes": [{"id": -4, "type": "event.start"}])")).ok());
        CHECK_FALSE(graph::parse_graph(doc_with(R"("nodes": [{"id": 4294967296, "type": "event.start"}])")).ok());
        CHECK_FALSE(graph::parse_graph(doc_with(R"("nodes": [{"type": "event.start"}])")).ok());
    }
    SUBCASE("a huge or negative Sequence output count is clamped, not cast out of range (ADR-1405)") {
        auto g = graph::parse_graph(doc_with(R"("nodes": [{"id": 1, "type": "flow.sequence", "config": {"outputs": 1e30}},
                                                      {"id": 2, "type": "flow.sequence", "config": {"outputs": -1e30}}])"));
        REQUIRE(g.ok());
        CHECK(g->output_pins(*g->node(1)).size() == static_cast<std::size_t>(graph::kMaxSequenceOutputs));
        CHECK(g->output_pins(*g->node(2)).size() == 2);
    }
    SUBCASE("next_id never hands out an id already in the file") {
        auto g = graph::parse_graph(doc_with(R"("next_id": 1, "nodes": [{"id": 40, "type": "event.start"}],
                                               "comments": [{"id": 41, "text": "x"}])"));
        REQUIRE(g.ok());
        CHECK(g->add_node("debug.log") == 42);
    }
    SUBCASE("unknown node types are kept and reported") {
        auto g = graph::parse_graph(doc_with(R"("nodes": [{"id": 1, "type": "event.start"}, {"id": 2, "type": "mod.not_installed"}])"));
        REQUIRE(g.ok());
        REQUIRE(g->node(2) != nullptr);
        CHECK(g->node(2)->type == "mod.not_installed");
        CHECK(has_error(graph::validate_graph(*g), 2, ""));
        CHECK(graph::serialize_graph(*g).find("mod.not_installed") != std::string::npos);
    }
    SUBCASE("links to missing nodes or pins are reported, not followed") {
        auto g = graph::parse_graph(doc_with(R"("nodes": [{"id": 1, "type": "event.start"}, {"id": 2, "type": "debug.log"}],
                                               "links": [{"from": [1, "out"], "to": [2, "in"]},
                                                         {"from": [7, "result"], "to": [2, "message"]},
                                                         {"from": [1, "out"], "to": [2, "no_such_pin"]}])"));
        REQUIRE(g.ok());
        const auto diags = graph::validate_graph(*g);
        CHECK_FALSE(diags.empty());
        const auto compiled = graph::compile_graph(*g);
        CHECK_FALSE(compiled.ok());
    }
    SUBCASE("link node ids past 32 bits are not truncated onto another node (ADR-1426)") {
        // 4294967297 is 2^32 + 1 and 4294967298 is 2^32 + 2; truncated, they would wire node 1 to node 2.
        auto g = graph::parse_graph(doc_with(R"("nodes": [{"id": 1, "type": "event.start"}, {"id": 2, "type": "debug.log"}],
                                               "links": [{"from": [4294967297, "out"], "to": [2, "in"]},
                                                         {"from": [1, "out"], "to": [4294967298, "in"]}])"));
        REQUIRE(g.ok());
        REQUIRE(g->links.size() == 2);
        CHECK(g->links[0].from_node == 0);
        CHECK(g->links[1].to_node == 0);
        CHECK_FALSE(graph::validate_graph(*g).empty());
    }
    SUBCASE("wrong value types fall back to defaults") {
        auto g = graph::parse_graph(doc_with(R"("nodes": [{"id": 1, "type": "event.start", "position": "left", "inputs": 5,
                                                          "config": [], "breakpoint": "yes", "comment": 3}])"));
        REQUIRE(g.ok());
        const auto* n = g->node(1);
        REQUIRE(n != nullptr);
        CHECK(n->x == 0.0f);
        CHECK(n->inputs.is_object());
        CHECK(n->config.is_object());
        CHECK_FALSE(n->breakpoint);
        CHECK(n->comment.empty());
    }
    SUBCASE("comment frames keep a usable size and colour") {
        auto g = graph::parse_graph(doc_with(R"("comments": [{"id": 3, "text": "t", "rect": [0, 0, 1, -5], "color": [9, -1, 0.5]}])"));
        REQUIRE(g.ok());
        REQUIRE(g->comments.size() == 1);
        CHECK(g->comments[0].width >= 40.0f);
        CHECK(g->comments[0].height >= 40.0f);
        CHECK(g->comments[0].color[0] == 1.0f);
        CHECK(g->comments[0].color[1] == 0.0f);
        CHECK(g->comments[0].color[2] == 0.5f);
    }
}

TEST_CASE("graph format: material graphs round-trip and compile to the same source after a reload") {
    const ScriptGraph g = graph::starter_material_graph();
    const std::string text = graph::serialize_graph(g);
    CHECK(text.find("\"domain\": \"material\"") != std::string::npos);
    auto back = graph::parse_graph(text);
    REQUIRE(back.ok());
    CHECK(back->domain == GraphDomain::Material);
    CHECK(graph::serialize_graph(*back) == text);
    const auto a = graph::compile_material_graph(g, "starter.vmatgraph");
    const auto b = graph::compile_material_graph(*back, "starter.vmatgraph");
    REQUIRE_MESSAGE(a.ok(), a.error_text());
    CHECK(a.source == b.source);
    CHECK(a.source.find("void surface(") != std::string::npos);
    auto glsl = graph::material_graph_to_glsl(text, "starter.vmatgraph");
    REQUIRE(glsl.ok());
    CHECK(*glsl == a.source);
    // A script graph is not a material: the text entry point says so instead of emitting GLSL.
    ScriptGraph script;
    (void)script.add_node("event.start");
    CHECK_FALSE(graph::material_graph_to_glsl(graph::serialize_graph(script), "script.vgraph").ok());
}
