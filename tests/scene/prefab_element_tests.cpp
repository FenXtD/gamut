// SPDX-License-Identifier: Apache-2.0
// Prefab overrides of single array elements (ADR-0482): detection, updates, revert, apply.
#include "doctest.h"
#include "gamut/scene/prefab.hpp"
#include "gamut/scene/reflect.hpp"

#include <ostream>
#include <unordered_map>

using namespace gamut;
using namespace gamut::scene;
using json::Value;
using math::Vec3;

namespace {

// A patrol route: a list of points (overridden element by element) and a speed.
struct RouteComponent {
    std::vector<Vec3> points;
    Vec3 offset{};
    float speed{1};
};

void register_route() {
    static const bool once = [] {
        Schema<RouteComponent>("TestRoute", "Test")
            .field(&RouteComponent::points, "points")
            .field(&RouteComponent::offset, "offset")
            .field(&RouteComponent::speed, "speed")
            .commit();
        return true;
    }();
    (void)once;
}

Uuid fixed(const char* text) {
    Uuid u;
    REQUIRE(Uuid::parse(text, u));
    return u;
}

Prefab make_guard(std::vector<Vec3> points, float speed = 1) {
    register_route();
    Scene s;
    const Entity root = s.create("Guard", kNullEntity, fixed("b0000000-0000-4000-8000-000000000001"));
    const Entity path = s.create("Path", root, fixed("b0000000-0000-4000-8000-000000000002"));
    auto& r = s.world().add<RouteComponent>(path);
    r.points = std::move(points);
    r.speed = speed;
    return make_prefab(s, root);
}

Entity path_of(const Scene& s, Entity root) { return s.children(root).front(); }

// Records the overrides an edit makes, as Studio does after each Inspector change.
void edit(Scene& s, Entity e, const Prefab& p, const std::function<void(RouteComponent&)>& f) {
    const Value before = s.save_entity(e);
    f(*s.world().get<RouteComponent>(e));
    for (const auto& [comp, field] : override_changes(before, s.save_entity(e))) (void)mark_override(s, e, comp, p, field);
}

const std::vector<PrefabOverride>& overrides(const Scene& s, Entity root) { return s.world().get<PrefabInstance>(root)->overrides; }

} // namespace

TEST_CASE("prefab elements: editing one point overrides only that element (ADR-0482)") {
    const Uuid asset = Uuid::generate();
    const Prefab v1 = make_guard({{0, 0, 0}, {1, 0, 0}, {2, 0, 0}});
    Scene s;
    auto root = instantiate(s, v1, asset);
    REQUIRE(root);
    const Entity path = path_of(s, *root);
    edit(s, path, v1, [](RouteComponent& r) { r.points[1] = {1, 0, 5}; });
    REQUIRE(overrides(s, *root).size() == 1);
    CHECK(overrides(s, *root)[0].field == "points[1]");
    CHECK(is_field_overridden(s, path, "TestRoute", "points", v1));
    CHECK(is_field_overridden(s, path, "TestRoute", "points[1]", v1));
    CHECK_FALSE(is_field_overridden(s, path, "TestRoute", "points[0]", v1));

    // The prefab moves the other points and changes speed: those arrive, the edited point stays.
    const Prefab v2 = make_guard({{0, 3, 0}, {1, 3, 0}, {2, 3, 0}}, 2.0f);
    REQUIRE(update_instance(s, *root, v2));
    const auto* r = s.world().get<RouteComponent>(path_of(s, *root));
    REQUIRE(r->points.size() == 3);
    CHECK(r->points[0] == Vec3{0, 3, 0});
    CHECK(r->points[1] == Vec3{1, 0, 5});
    CHECK(r->points[2] == Vec3{2, 3, 0});
    CHECK(r->speed == doctest::Approx(2.0f));

    // The override survives saving and loading the instance.
    Scene copy;
    REQUIRE(copy.restore_entity(s.save_entity(*root)));
    const Entity croot = copy.find(s.uuid(*root));
    REQUIRE(copy.world().get<PrefabInstance>(croot)->overrides == overrides(s, *root));
}

TEST_CASE("prefab elements: number vectors stay whole fields and length changes take the whole array (ADR-0482)") {
    const Uuid asset = Uuid::generate();
    const Prefab v1 = make_guard({{0, 0, 0}, {1, 0, 0}});
    Scene s;
    auto root = instantiate(s, v1, asset);
    REQUIRE(root);
    const Entity path = path_of(s, *root);
    edit(s, path, v1, [](RouteComponent& r) { r.offset.y = 4; });
    REQUIRE(overrides(s, *root).size() == 1);
    CHECK(overrides(s, *root)[0].field == "offset");
    edit(s, path, v1, [](RouteComponent& r) { r.points.push_back({9, 9, 9}); });
    REQUIRE(overrides(s, *root).size() == 2);
    CHECK(overrides(s, *root)[1].field == "points");
    // A whole-array override already covers its elements.
    CHECK_FALSE(mark_override(s, path, "TestRoute", v1, "points[0]"));
    REQUIRE(update_instance(s, *root, make_guard({{5, 5, 5}})));
    CHECK(s.world().get<RouteComponent>(path_of(s, *root))->points.size() == 3);
}

TEST_CASE("prefab elements: whole-array overrides replace element overrides; reverts drop them (ADR-0482)") {
    const Uuid asset = Uuid::generate();
    const Prefab v1 = make_guard({{0, 0, 0}, {1, 0, 0}, {2, 0, 0}});
    Scene s;
    auto root = instantiate(s, v1, asset);
    REQUIRE(root);
    Entity path = path_of(s, *root);
    edit(s, path, v1, [](RouteComponent& r) {
        r.points[0] = {0, 1, 0};
        r.points[2] = {2, 1, 0};
    });
    CHECK(overrides(s, *root).size() == 2);
    CHECK(overridden_fields(s, path, "TestRoute", v1) == std::vector<std::string>{"points[0]", "points[2]"});
    // Reverting one element.
    CHECK(remove_override(s, path, "TestRoute", v1, "points[2]"));
    REQUIRE(update_instance(s, *root, v1));
    path = path_of(s, *root);
    CHECK(s.world().get<RouteComponent>(path)->points[0] == Vec3{0, 1, 0});
    CHECK(s.world().get<RouteComponent>(path)->points[2] == Vec3{2, 0, 0});
    // Marking the whole array replaces the element override; reverting the array drops all.
    CHECK(mark_override(s, path, "TestRoute", v1, "points"));
    CHECK(overridden_fields(s, path, "TestRoute", v1) == std::vector<std::string>{"points"});
    CHECK(mark_override(s, path, "TestRoute", v1, "speed"));
    edit(s, path, v1, [](RouteComponent& r) { r.points[1] = {7, 7, 7}; }); // covered by "points"
    CHECK(remove_override(s, path, "TestRoute", v1, "points"));
    CHECK(overridden_fields(s, path, "TestRoute", v1) == std::vector<std::string>{"speed"});
    // A prefab whose array got shorter drops the element override's value with the element.
    edit(s, path, v1, [](RouteComponent& r) { r.points[2] = {2, 9, 0}; });
    REQUIRE(update_instance(s, *root, make_guard({{0, 0, 0}})));
    CHECK(s.world().get<RouteComponent>(path_of(s, *root))->points.size() == 1);
}

TEST_CASE("prefab elements: applying an element writes only that element into the prefab (ADR-0482)") {
    const Uuid asset = Uuid::generate();
    std::unordered_map<Uuid, Prefab, UuidHash> files;
    files[asset] = make_guard({{0, 0, 0}, {1, 0, 0}});
    const PrefabLoader load = [&](const Uuid& a) -> Result<Prefab> {
        const auto it = files.find(a);
        if (it == files.end()) return make_error(ErrorCode::NotFound, "no prefab");
        return it->second;
    };
    Scene s;
    auto root = instantiate(s, files[asset], asset);
    REQUIRE(root);
    const Entity path = path_of(s, *root);
    edit(s, path, files[asset], [](RouteComponent& r) {
        r.points[1] = {1, 8, 0};
        r.speed = 3;
    });
    // Someone else changed point 0 in the prefab meanwhile.
    Prefab theirs = make_guard({{4, 0, 0}, {1, 0, 0}});
    files[asset] = theirs;
    auto edits = apply_override(s, path, "TestRoute", 0, load, "points[1]");
    REQUIRE(edits);
    REQUIRE(edits->size() == 1);
    Scene check;
    auto back = instantiate(check, (*edits)[0].prefab, asset);
    REQUIRE(back);
    const auto* r = check.world().get<RouteComponent>(path_of(check, *back));
    CHECK(r->points[0] == Vec3{4, 0, 0}); // their edit kept
    CHECK(r->points[1] == Vec3{1, 8, 0}); // ours applied
    CHECK(r->speed == doctest::Approx(1.0f)); // not applied
    CHECK(overridden_fields(s, path, "TestRoute", files[asset]) == std::vector<std::string>{"speed"});
    CHECK_FALSE(apply_override(s, path, "TestRoute", 0, load, "points[7]"));
}
