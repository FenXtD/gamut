// SPDX-License-Identifier: Apache-2.0
// Three-way merge of Gamut JSON documents (ADR-0578): entities matched by uuid, field-level
// conflicts, string sets, hierarchy repair and a scene round trip through the Scene API.
#include "doctest.h"
#include "gamut/scene/merge.hpp"
#include "gamut/scene/scene.hpp"

#include <algorithm>
#include <ostream>
#include <string>

using namespace gamut;
using namespace gamut::scene;
using json::Value;
using math::Vec3;

namespace {

Value parse(const char* text) {
    auto v = json::parse(text);
    REQUIRE(v);
    return *v;
}

MergeResult merge(const Value& b, const Value& o, const Value& t, MergePrefer prefer = MergePrefer::Ours) {
    MergeOptions opt;
    opt.prefer = prefer;
    auto r = merge_documents(b, o, t, opt);
    REQUIRE(r);
    return *r;
}

const Value* entity(const Value& doc, std::string_view uuid) {
    for (const Value& e : doc["entities"].as_array())
        if (e["uuid"].as_string() == uuid) return &e;
    return nullptr;
}

std::vector<std::string> uuids(const Value& doc) {
    std::vector<std::string> r;
    for (const Value& e : doc["entities"].as_array()) r.push_back(e["uuid"].as_string());
    return r;
}

constexpr const char* kBase = R"({
  "format": "gamut.scene", "version": 1, "name": "Level",
  "entities": [
    {"uuid": "aaaaaaaa-0000-0000-0000-000000000001", "name": "Camera",
     "components": {"Transform": {"position": [0, 2, 10], "scale": [1, 1, 1]}, "Camera": {"fov_y": 60}}},
    {"uuid": "aaaaaaaa-0000-0000-0000-000000000002", "name": "Player",
     "components": {"Transform": {"position": [0, 0, 0], "scale": [1, 1, 1]}, "Tags": {"tags": ["player"]}}},
    {"uuid": "aaaaaaaa-0000-0000-0000-000000000003", "name": "Crate", "parent": "aaaaaaaa-0000-0000-0000-000000000002",
     "components": {"Transform": {"position": [1, 0, 0], "scale": [1, 1, 1]}}}
  ]})";

} // namespace

TEST_CASE("merge: unchanged and one-sided edits take the changed side") {
    const Value base = parse(kBase);
    MergeResult same = merge(base, base, base);
    CHECK(same.clean());
    CHECK(same.merged == base);

    Value theirs = parse(kBase);
    auto& comps = theirs.as_object()[3].second.as_array()[1];
    comps.set("name", "Hero");
    MergeResult r = merge(base, base, theirs);
    CHECK(r.clean());
    CHECK(r.merged == theirs);
    CHECK(r.stats.changes_from_theirs == 1);
}

TEST_CASE("merge: different fields of one entity and different entities merge cleanly") {
    const Value base = parse(kBase);
    // Ours moves the player and changes the camera fov; theirs renames the player, scales it,
    // adds a light and deletes the crate.
    Value ours = parse(R"({
  "format": "gamut.scene", "version": 1, "name": "Level",
  "entities": [
    {"uuid": "aaaaaaaa-0000-0000-0000-000000000001", "name": "Camera",
     "components": {"Transform": {"position": [0, 2, 10], "scale": [1, 1, 1]}, "Camera": {"fov_y": 75}}},
    {"uuid": "aaaaaaaa-0000-0000-0000-000000000002", "name": "Player",
     "components": {"Transform": {"position": [3, 0, 4], "scale": [1, 1, 1]}, "Tags": {"tags": ["player"]}}},
    {"uuid": "aaaaaaaa-0000-0000-0000-000000000003", "name": "Crate", "parent": "aaaaaaaa-0000-0000-0000-000000000002",
     "components": {"Transform": {"position": [1, 0, 0], "scale": [1, 1, 1]}}}
  ]})");
    Value theirs = parse(R"({
  "format": "gamut.scene", "version": 1, "name": "Level",
  "entities": [
    {"uuid": "aaaaaaaa-0000-0000-0000-000000000001", "name": "Camera",
     "components": {"Transform": {"position": [0, 2, 10], "scale": [1, 1, 1]}, "Camera": {"fov_y": 60}}},
    {"uuid": "aaaaaaaa-0000-0000-0000-000000000002", "name": "Hero",
     "components": {"Transform": {"position": [0, 0, 0], "scale": [2, 2, 2]}, "Tags": {"tags": ["player", "hero"]}}},
    {"uuid": "aaaaaaaa-0000-0000-0000-000000000004", "name": "Sun",
     "components": {"Light": {"type": "directional", "intensity": 3}}}
  ]})");
    MergeResult r = merge(base, ours, theirs);
    CHECK(r.clean());
    CHECK(describe_conflicts(r.conflicts).empty());
    const Value& m = r.merged;
    CHECK(uuids(m) == std::vector<std::string>{"aaaaaaaa-0000-0000-0000-000000000001", "aaaaaaaa-0000-0000-0000-000000000002",
                                               "aaaaaaaa-0000-0000-0000-000000000004"});
    const Value* player = entity(m, "aaaaaaaa-0000-0000-0000-000000000002");
    REQUIRE(player);
    CHECK((*player)["name"].as_string() == "Hero");
    CHECK((*player)["components"]["Transform"]["position"] == parse("[3, 0, 4]"));
    CHECK((*player)["components"]["Transform"]["scale"] == parse("[2, 2, 2]"));
    CHECK((*player)["components"]["Tags"]["tags"] == parse(R"(["player", "hero"])"));
    CHECK(m["entities"][0]["components"]["Camera"]["fov_y"].as_number() == 75);
    CHECK(r.stats.elements_added == 1);
    CHECK(r.stats.elements_removed == 1);
}

TEST_CASE("merge: same field changed on both sides is a conflict with a readable path") {
    const Value base = parse(kBase);
    Value ours = base, theirs = base;
    ours.as_object()[3].second.as_array()[1].as_object()[2].second.as_object()[0].second.as_object()[0].second = parse("[5, 0, 0]");
    theirs.as_object()[3].second.as_array()[1].as_object()[2].second.as_object()[0].second.as_object()[0].second = parse("[7, 0, 9]");
    MergeResult r = merge(base, ours, theirs);
    REQUIRE(r.conflicts.size() == 1);
    CHECK(r.conflicts[0].kind == MergeConflictKind::BothChanged);
    CHECK(r.conflicts[0].path == "entities[\"Player\" aaaaaaaa].components.Transform.position");
    CHECK(entity(r.merged, "aaaaaaaa-0000-0000-0000-000000000002")->operator[]("components")["Transform"]["position"] ==
          parse("[5, 0, 0]"));
    const std::string text = describe_conflicts(r.conflicts);
    CHECK(text.find("both changed (ours [5,0,0], theirs [7,0,9]; kept ours)") != std::string::npos);

    MergeResult t = merge(base, ours, theirs, MergePrefer::Theirs);
    REQUIRE(t.conflicts.size() == 1);
    CHECK(t.conflicts[0].took_theirs);
    CHECK(entity(t.merged, "aaaaaaaa-0000-0000-0000-000000000002")->operator[]("components")["Transform"]["position"] ==
          parse("[7, 0, 9]"));
    const Value report = merge_report(t);
    CHECK(report["format"].as_string() == "gamut.merge_report");
    CHECK(report["conflicts"][0]["kept"].as_string() == "theirs");
}

TEST_CASE("merge: vectors merge axis by axis, rotations stay whole") {
    const Value base = parse(R"({"format": "gamut.scene", "version": 1, "entities": [
        {"uuid": "aaaaaaaa-0000-0000-0000-000000000001", "name": "Crate", "components": {"Transform": {
         "position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]},
         "MeshRenderer": {"base_color": [0.5, 0.5, 0.5, 1], "uv": [0, 0, 1, 1, 2]}}}]})");
    auto edit = [&](const char* position, const char* rotation, const char* color, const char* uv) {
        Value doc = base;
        Value& comps = doc.as_object()[2].second.as_array()[0].as_object()[2].second;
        Value& tf = comps.as_object()[0].second;
        tf.set("position", parse(position));
        tf.set("rotation", parse(rotation));
        Value& mr = comps.as_object()[1].second;
        mr.set("base_color", parse(color));
        mr.set("uv", parse(uv));
        return doc;
    };
    auto field = [](const Value& doc, const char* comp, const char* key) -> const Value& {
        return doc["entities"][0]["components"][comp][key];
    };

    // Ours moves along X, tints red and yaws; theirs moves along Z, fades alpha and pitches.
    const Value ours = edit("[4, 0, 0]", "[0, 0.7071068, 0, 0.7071068]", "[1, 0.5, 0.5, 1]", "[0, 0, 1, 1, 3]");
    const Value theirs = edit("[0, 0, -2]", "[0.7071068, 0, 0, 0.7071068]", "[0.5, 0.5, 0.5, 0.25]", "[0, 0, 1, 1, 4]");
    MergeResult r = merge(base, ours, theirs);
    CHECK(field(r.merged, "Transform", "position") == parse("[4, 0, -2]"));
    CHECK(field(r.merged, "MeshRenderer", "base_color") == parse("[1, 0.5, 0.5, 0.25]"));
    // A quaternion is never mixed, and lists longer than four numbers stay atomic.
    REQUIRE(r.conflicts.size() == 2);
    CHECK(r.conflicts[0].path.ends_with("Transform.rotation"));
    CHECK(r.conflicts[1].path.ends_with("MeshRenderer.uv"));
    CHECK(field(r.merged, "Transform", "rotation") == parse("[0, 0.7071068, 0, 0.7071068]"));

    // One axis changed differently on both sides conflicts on the whole vector, holding the
    // preferred side as it was.
    const Value a = edit("[4, 0, 1]", "[0, 0, 0, 1]", "[0.5, 0.5, 0.5, 1]", "[0, 0, 1, 1, 2]");
    const Value b = edit("[6, 0, 0]", "[0, 0, 0, 1]", "[0.5, 0.5, 0.5, 1]", "[0, 0, 1, 1, 2]");
    MergeResult c = merge(base, a, b);
    REQUIRE(c.conflicts.size() == 1);
    CHECK(c.conflicts[0].path.ends_with("Transform.position"));
    CHECK(field(c.merged, "Transform", "position") == parse("[4, 0, 1]"));
    CHECK(field(merge(base, a, b, MergePrefer::Theirs).merged, "Transform", "position") == parse("[6, 0, 0]"));

    // Vectors that changed length, or have no common ancestor, are not merged by axis.
    CHECK_FALSE(merge(base, edit("[1, 0]", "[0, 0, 0, 1]", "[0.5, 0.5, 0.5, 1]", "[0, 0, 1, 1, 2]"),
                      edit("[0, 0, 3]", "[0, 0, 0, 1]", "[0.5, 0.5, 0.5, 1]", "[0, 0, 1, 1, 2]"))
                    .clean());
    CHECK_FALSE(merge(Value(), ours, theirs).clean());
}

TEST_CASE("merge: lists without an identity merge by position when no element changed twice") {
    const Value base = parse(R"({"points": [[0, 0, 0], [1, 0, 0], [2, 0, 0]],
        "keys": [{"t": 0, "v": 1}, {"t": 1, "v": 2}, {"t": 2, "v": 3}]})");
    // Ours moves the first point and edits the last key; theirs moves the last point and the
    // first key. Every position changed on one side only: clean.
    const Value ours = parse(R"({"points": [[0, 1, 0], [1, 0, 0], [2, 0, 0]],
        "keys": [{"t": 0, "v": 1}, {"t": 1, "v": 2}, {"t": 2, "v": 9}]})");
    const Value theirs = parse(R"({"points": [[0, 0, 0], [1, 0, 0], [2, 0, 5]],
        "keys": [{"t": 0, "v": 7}, {"t": 1, "v": 2}, {"t": 2, "v": 3}]})");
    MergeResult r = merge(base, ours, theirs);
    CHECK(r.clean());
    CHECK(r.merged["points"] == parse("[[0, 1, 0], [1, 0, 0], [2, 0, 5]]"));
    CHECK(r.merged["keys"] == parse(R"([{"t": 0, "v": 7}, {"t": 1, "v": 2}, {"t": 2, "v": 9}])"));

    // A reorder on one side and an edit on the other touch the same position: one conflict on
    // the whole list, holding ours, never a mix of the two orders.
    const Value swapped = parse(R"({"points": [[1, 0, 0], [0, 0, 0], [2, 0, 0]],
        "keys": [{"t": 0, "v": 1}, {"t": 1, "v": 2}, {"t": 2, "v": 3}]})");
    const Value edited = parse(R"({"points": [[0, 0, 4], [1, 0, 0], [2, 0, 0]],
        "keys": [{"t": 0, "v": 1}, {"t": 1, "v": 2}, {"t": 2, "v": 3}]})");
    MergeResult c = merge(base, swapped, edited);
    REQUIRE(c.conflicts.size() == 1);
    CHECK(c.conflicts[0].path == "points");
    CHECK(c.merged["points"] == swapped["points"]);

    // An added point is a length change, merged by alignment (ADR-1228): an append on one side
    // and an edit of the first point on the other no longer conflict.
    const Value longer = parse(R"({"points": [[0, 0, 0], [1, 0, 0], [2, 0, 0], [3, 0, 0]],
        "keys": [{"t": 0, "v": 1}, {"t": 1, "v": 2}, {"t": 2, "v": 3}]})");
    MergeResult appended = merge(base, longer, edited);
    CHECK(appended.clean());
    CHECK(appended.merged["points"] == parse("[[0, 0, 4], [1, 0, 0], [2, 0, 0], [3, 0, 0]]"));
}

TEST_CASE("merge: lists whose length changed merge by alignment when the edits do not overlap (ADR-1228)") {
    const Value base = parse(R"({"points": [{"p": 0}, {"p": 1}, {"p": 2}, {"p": 3}, {"p": 4}, {"p": 5}]})");

    // Ours inserts a point after 1; theirs deletes point 4. Different stretches: clean.
    const Value inserted = parse(R"({"points": [{"p": 0}, {"p": 1}, {"p": 1.5}, {"p": 2}, {"p": 3}, {"p": 4}, {"p": 5}]})");
    const Value removed = parse(R"({"points": [{"p": 0}, {"p": 1}, {"p": 2}, {"p": 3}, {"p": 5}]})");
    MergeResult r = merge(base, inserted, removed);
    CHECK(r.clean());
    CHECK(r.merged["points"] == parse(R"([{"p": 0}, {"p": 1}, {"p": 1.5}, {"p": 2}, {"p": 3}, {"p": 5}])"));
    CHECK(r.stats.changes_from_ours == 1);
    CHECK(r.stats.changes_from_theirs == 1);
    // The same merge with the sides swapped gives the same list.
    MergeResult swapped = merge(base, removed, inserted);
    CHECK(swapped.clean());
    CHECK(swapped.merged["points"] == r.merged["points"]);

    // Insertions at both ends and an edit in the middle, all from different sides.
    const Value ends = parse(R"({"points": [{"p": -1}, {"p": 0}, {"p": 1}, {"p": 2}, {"p": 3}, {"p": 4}, {"p": 5}, {"p": 6}]})");
    const Value middle = parse(R"({"points": [{"p": 0}, {"p": 1}, {"p": 2}, {"p": 30}, {"p": 4}, {"p": 5}]})");
    MergeResult m = merge(base, ends, middle);
    CHECK(m.clean());
    CHECK(m.merged["points"] ==
          parse(R"([{"p": -1}, {"p": 0}, {"p": 1}, {"p": 2}, {"p": 30}, {"p": 4}, {"p": 5}, {"p": 6}])"));

    // Both sides made the same insertion: taken once.
    MergeResult same = merge(base, inserted, inserted);
    CHECK(same.clean());
    CHECK(same.merged["points"] == inserted["points"]);

    // Both sides insert different points at the same place: one conflict on the whole list,
    // holding the preferred side.
    const Value other = parse(R"({"points": [{"p": 0}, {"p": 1}, {"p": 1.25}, {"p": 2}, {"p": 3}, {"p": 4}, {"p": 5}]})");
    MergeResult c = merge(base, inserted, other);
    REQUIRE(c.conflicts.size() == 1);
    CHECK(c.conflicts[0].path == "points");
    CHECK(c.merged["points"] == inserted["points"]);
    MergeResult ct = merge(base, inserted, other, MergePrefer::Theirs);
    CHECK(ct.merged["points"] == other["points"]);

    // An edit next to a deletion on the other side touches one stretch: a conflict, as in git.
    const Value edit2 = parse(R"({"points": [{"p": 0}, {"p": 1}, {"p": 20}, {"p": 3}, {"p": 4}, {"p": 5}]})");
    const Value drop3 = parse(R"({"points": [{"p": 0}, {"p": 1}, {"p": 2}, {"p": 4}, {"p": 5}]})");
    CHECK_FALSE(merge(base, edit2, drop3).clean());

    // One side deletes a point the other edited: the point's stretch changed twice.
    const Value drop2 = parse(R"({"points": [{"p": 0}, {"p": 1}, {"p": 3}, {"p": 4}, {"p": 5}]})");
    CHECK_FALSE(merge(base, edit2, drop2).clean());

    // Both sides emptied or rebuilt the list from scratch differently: a conflict.
    CHECK_FALSE(merge(base, parse(R"({"points": [{"p": 9}]})"), parse(R"({"points": [{"p": 8}, {"p": 7}]})")).clean());

    // Lists of plain numbers are not aligned (matrices and UV sets stay whole).
    const Value nums = parse(R"({"m": [1, 2, 3, 4, 5, 6]})");
    CHECK_FALSE(merge(nums, parse(R"({"m": [0, 1, 2, 3, 4, 5, 6]})"), parse(R"({"m": [1, 2, 3, 4, 5, 9]})")).clean());
}

TEST_CASE("merge: aligned list merge of a long spline stays fast and exact (ADR-1228)") {
    json::Array pts;
    for (int i = 0; i < 2000; ++i) pts.emplace_back(json::Array{Value(static_cast<double>(i)), Value(0.0), Value(0.0)});
    Value base(json::Object{{"points", Value(pts)}});
    json::Array o = pts, t = pts;
    o.insert(o.begin() + 100, Value(json::Array{Value(100.5), Value(1.0), Value(0.0)}));
    t.erase(t.begin() + 1500, t.begin() + 1510);
    t[1800] = Value(json::Array{Value(1810.0), Value(0.0), Value(7.0)}); // base point 1810
    MergeResult r = merge(base, Value(json::Object{{"points", Value(o)}}), Value(json::Object{{"points", Value(t)}}));
    CHECK(r.clean());
    REQUIRE(r.merged["points"].size() == 1991);
    CHECK(r.merged["points"][100][0].as_number() == doctest::Approx(100.5));
    CHECK(r.merged["points"][1501][0].as_number() == doctest::Approx(1510));
    CHECK(r.merged["points"][1801][2].as_number() == doctest::Approx(7));
}

TEST_CASE("merge: an entity edited on one side and deleted on the other is kept and reported") {
    const Value base = parse(kBase);
    Value ours = base;
    // Ours edits the crate; theirs deletes it.
    ours.as_object()[3].second.as_array()[2].set("name", "Big Crate");
    Value theirs = base;
    theirs.as_object()[3].second.as_array().pop_back();
    MergeResult r = merge(base, ours, theirs);
    REQUIRE(r.conflicts.size() == 1);
    CHECK(r.conflicts[0].kind == MergeConflictKind::ChangedAndDeleted);
    CHECK(entity(r.merged, "aaaaaaaa-0000-0000-0000-000000000003"));
    MergeResult t = merge(base, ours, theirs, MergePrefer::Theirs);
    CHECK_FALSE(entity(t.merged, "aaaaaaaa-0000-0000-0000-000000000003"));
}

TEST_CASE("merge: a child added under an entity the other side deleted moves to a surviving ancestor") {
    const Value base = parse(kBase);
    // Ours adds a Hat under the Crate; theirs deletes the Crate (unchanged in ours).
    Value ours = base;
    ours.as_object()[3].second.push(parse(R"({"uuid": "aaaaaaaa-0000-0000-0000-000000000005", "name": "Hat",
        "parent": "aaaaaaaa-0000-0000-0000-000000000003", "components": {}})"));
    Value theirs = base;
    theirs.as_object()[3].second.as_array().pop_back();
    MergeResult r = merge(base, ours, theirs);
    REQUIRE(r.conflicts.size() == 1);
    CHECK(r.conflicts[0].kind == MergeConflictKind::ParentDeleted);
    const Value* hat = entity(r.merged, "aaaaaaaa-0000-0000-0000-000000000005");
    REQUIRE(hat);
    CHECK((*hat)["parent"].as_string() == "aaaaaaaa-0000-0000-0000-000000000002"); // the crate's parent
    CHECK_FALSE(entity(r.merged, "aaaaaaaa-0000-0000-0000-000000000003"));
}

TEST_CASE("merge: parents stay before children when the other side re-parents") {
    const Value base = parse(R"({"format": "gamut.prefab", "entities": [
        {"uuid": "r", "name": "Root"}, {"uuid": "a", "name": "A", "parent": "r"}]})");
    // Theirs adds B as a root at the end; ours moves A under B? B only exists in theirs, so
    // ours instead adds C under A while theirs makes A a child of a new B appended at the end.
    const Value ours = parse(R"({"format": "gamut.prefab", "entities": [
        {"uuid": "r", "name": "Root"}, {"uuid": "a", "name": "A", "parent": "r"}, {"uuid": "c", "name": "C", "parent": "a"}]})");
    const Value theirs = parse(R"({"format": "gamut.prefab", "entities": [
        {"uuid": "r", "name": "Root"}, {"uuid": "a", "name": "A", "parent": "b"}, {"uuid": "b", "name": "B", "parent": "r"}]})");
    MergeResult r = merge(base, ours, theirs);
    CHECK(r.clean());
    const auto order = uuids(r.merged);
    REQUIRE(order.size() == 4);
    auto pos = [&](const char* u) { return std::find(order.begin(), order.end(), u) - order.begin(); };
    CHECK(pos("r") == 0);
    CHECK(pos("b") < pos("a"));
    CHECK(pos("a") < pos("c"));
}

TEST_CASE("merge: reordering on one side is kept; additions follow their neighbour") {
    const Value base = parse(R"({"format": "gamut.anim", "states": [{"name": "Idle"}, {"name": "Walk"}, {"name": "Run"}]})");
    const Value ours = parse(R"({"format": "gamut.anim", "states": [{"name": "Run"}, {"name": "Idle"}, {"name": "Walk"}]})");
    const Value theirs = parse(
        R"({"format": "gamut.anim", "states": [{"name": "Idle"}, {"name": "Jump"}, {"name": "Walk"}, {"name": "Run", "speed": 2}]})");
    MergeResult r = merge(base, ours, theirs);
    CHECK(r.clean());
    CHECK(r.merged["states"] == parse(R"([{"name": "Run", "speed": 2}, {"name": "Idle"}, {"name": "Jump"}, {"name": "Walk"}])"));
}

TEST_CASE("merge: prefab overrides merge by component and field") {
    const Value base = parse(R"({"format": "gamut.scene", "overrides": [{"component": "Transform", "field": "position"}]})");
    const Value ours = parse(R"({"format": "gamut.scene", "overrides": [{"component": "Transform", "field": "position"},
        {"component": "Light", "field": "intensity"}]})");
    const Value theirs = parse(R"({"format": "gamut.scene", "overrides": [{"component": "Transform", "field": "position"},
        {"component": "MeshRenderer", "field": "material"}]})");
    MergeResult r = merge(base, ours, theirs);
    CHECK(r.clean());
    CHECK(r.merged["overrides"].size() == 3);
}

TEST_CASE("merge: both added without a base, different formats and bad input") {
    const Value a = parse(R"({"format": "gamut.scene", "name": "A"})");
    const Value b = parse(R"({"format": "gamut.scene", "name": "B"})");
    MergeResult r = merge(Value(), a, b);
    REQUIRE(r.conflicts.size() == 1);
    CHECK(r.conflicts[0].kind == MergeConflictKind::BothAdded);
    CHECK(r.conflicts[0].path == "name");

    CHECK_FALSE(merge_documents(Value(), a, parse(R"({"format": "gamut.material"})")));
    CHECK_FALSE(merge_documents(Value(), Value(3), a));
    CHECK_FALSE(merge_documents(parse("[1]"), a, a));
}

TEST_CASE("merge: conflicting re-parents form no cycle in the result") {
    const Value base = parse(R"({"format": "gamut.scene", "entities": [{"uuid": "x", "name": "X"}, {"uuid": "y", "name": "Y"}]})");
    const Value ours = parse(R"({"format": "gamut.scene", "entities": [{"uuid": "x", "name": "X", "parent": "y"}, {"uuid": "y", "name": "Y"}]})");
    const Value theirs = parse(R"({"format": "gamut.scene", "entities": [{"uuid": "x", "name": "X"}, {"uuid": "y", "name": "Y", "parent": "x"}]})");
    MergeResult r = merge(base, ours, theirs);
    CHECK_FALSE(r.clean());
    // Whatever was kept, loading needs every parent to appear before its child.
    std::vector<std::string> seen;
    for (const Value& e : r.merged["entities"].as_array()) {
        if (const Value* p = e.find("parent")) CHECK(std::find(seen.begin(), seen.end(), p->as_string()) != seen.end());
        seen.push_back(e["uuid"].as_string());
    }
}

TEST_CASE("merge: scenes edited through the Scene API merge and load") {
    Scene base_scene;
    const Entity player = base_scene.create("Player");
    const Entity crate = base_scene.create("Crate");
    base_scene.create("Lamp", crate);
    const Value base = base_scene.save();

    Scene ours_scene;
    REQUIRE(ours_scene.load(base));
    ours_scene.world().get<Transform>(ours_scene.find(base_scene.uuid(player)))->position = Vec3{4, 0, 0};
    ours_scene.create("Enemy");
    const Value ours = ours_scene.save();

    Scene theirs_scene;
    REQUIRE(theirs_scene.load(base));
    theirs_scene.world().get<Transform>(theirs_scene.find(base_scene.uuid(player)))->scale = Vec3{2, 2, 2};
    theirs_scene.destroy(theirs_scene.find(base_scene.uuid(crate))); // and its Lamp
    theirs_scene.create("Coin", theirs_scene.find(base_scene.uuid(player)));
    const Value theirs = theirs_scene.save();

    MergeResult r = merge(base, ours, theirs);
    CHECK(r.clean());
    Scene merged;
    REQUIRE(merged.load(r.merged));
    CHECK(merged.size() == 3); // Player, Enemy, Coin
    const Entity p = merged.find(base_scene.uuid(player));
    REQUIRE_FALSE(p.is_null());
    CHECK(merged.world().get<Transform>(p)->position.x == doctest::Approx(4));
    CHECK(merged.world().get<Transform>(p)->scale.y == doctest::Approx(2));
    CHECK(merged.children(p).size() == 1);
    CHECK_FALSE(merged.find_by_name("Enemy").is_null());
    CHECK(merged.find_by_name("Crate").is_null());
    // Merging a document with itself gives back the same bytes the engine writes.
    CHECK(json::stringify(merge(base, base, base).merged) == json::stringify(base));
}

TEST_CASE("merge: two-way diff names added, removed and changed entities (ADR-0580)") {
    const Value before = parse(R"({"format":"gamut.scene","version":3,"settings":{"gravity":-9.8},
      "entities":[{"uuid":"aaaaaaaa-1","name":"Player","components":{"Transform":{"position":[0,0,0]}}},
                  {"uuid":"bbbbbbbb-2","name":"Enemy"},
                  {"uuid":"cccccccc-3","name":"Old"}]})");
    const Value after = parse(R"({"format":"gamut.scene","version":3,"settings":{"gravity":-9.8,"fog":true},
      "entities":[{"uuid":"bbbbbbbb-2","name":"Enemy"},
                  {"uuid":"aaaaaaaa-1","name":"Hero","components":{"Transform":{"position":[1,0,0]},"Rigidbody":{}}},
                  {"uuid":"dddddddd-4","name":"Sun"}]})");
    const DocumentDiff d = diff_documents(before, after);
    CHECK(d.added == 2);   // settings.fog, Sun
    CHECK(d.removed == 1); // Old
    CHECK(d.changed == 1); // Player -> Hero (the reorder is not a change)
    CHECK(d.summary() == "2 added, 1 removed, 1 changed");
    const auto has = [&](DocumentChangeKind k, std::string_view needle) {
        return std::any_of(d.changes.begin(), d.changes.end(), [&](const DocumentChange& c) { return c.kind == k && c.path.find(needle) != std::string::npos; });
    };
    CHECK(has(DocumentChangeKind::Added, "settings.fog"));
    CHECK(has(DocumentChangeKind::Added, "\"Sun\""));
    CHECK(has(DocumentChangeKind::Removed, "\"Old\""));
    const auto hero = std::find_if(d.changes.begin(), d.changes.end(), [](const DocumentChange& c) { return c.kind == DocumentChangeKind::Changed; });
    REQUIRE(hero != d.changes.end());
    CHECK(hero->path.find("\"Hero\"") != std::string::npos);
    CHECK(std::find(hero->fields.begin(), hero->fields.end(), "name") != hero->fields.end());
    CHECK(std::find(hero->fields.begin(), hero->fields.end(), "components.Transform.position") != hero->fields.end());
    CHECK(std::find(hero->fields.begin(), hero->fields.end(), "components.Rigidbody") != hero->fields.end());

    CHECK(diff_documents(before, before).empty());
    CHECK(diff_documents(before, before).summary() == "no changes");
    const DocumentDiff capped = diff_documents(before, after, 1);
    CHECK(capped.changes.size() == 1);
    CHECK(capped.truncated);
    CHECK(capped.added + capped.removed + capped.changed == 4);
    CHECK(diff_documents(parse("[1,2]"), parse("[1,3]")).changed == 1);
}
