// SPDX-License-Identifier: Apache-2.0
// Nested prefabs and prefab variants (ADR-0270): links kept through prefab files, overrides at
// each level, cycles, missing prefabs, deleted inner entities and renamed components.
#include "doctest.h"
#include "gamut/core/fs.hpp"
#include "gamut/scene/prefab.hpp"

#include <filesystem>
#include <ostream>
#include <unordered_map>

using namespace gamut;
using namespace gamut::scene;
using json::Value;
using math::Vec3;

namespace {

// An in-memory prefab library standing in for the asset database.
struct Library {
    std::unordered_map<Uuid, Prefab, UuidHash> files;
    PrefabLoader loader() {
        return [this](const Uuid& a) -> Result<Prefab> {
            const auto it = files.find(a);
            if (it == files.end()) return make_error(ErrorCode::NotFound, "no prefab " + a.to_string());
            return it->second;
        };
    }
    Prefab resolved(const Uuid& a) {
        auto r = load_resolved_prefab(a, loader());
        REQUIRE(r);
        return *r;
    }
};

Entity child_named(const Scene& s, Entity parent, std::string_view name) {
    for (const Entity c : s.children(parent))
        if (s.world().get<Name>(c)->value == name) return c;
    return kNullEntity;
}

float light(const Scene& s, Entity e) { return s.world().get<LightComponent>(e)->intensity; }

Uuid fixed(const char* text) {
    Uuid u;
    REQUIRE(Uuid::parse(text, u));
    return u;
}

// Wheel: a cylinder with a Hub child carrying a light. Fixed uuids, so every version of the
// wheel built here is the same prefab content.
Prefab make_wheel(float hub_intensity = 1.0f) {
    Scene s;
    const Entity w = s.create("Wheel", kNullEntity, fixed("11111111-1111-4111-8111-111111111111"));
    s.world().add<MeshRendererComponent>(w).primitive = "cylinder";
    const Entity hub = s.create("Hub", w, fixed("22222222-2222-4222-8222-222222222222"));
    s.world().add<LightComponent>(hub).intensity = hub_intensity;
    return make_prefab(s, w);
}

struct CarSetup {
    Library lib;
    Uuid wheel = Uuid::generate();
    Uuid car = Uuid::generate();
};

// Car: a body with two Wheel instances; the right wheel's hub light is overridden to 5.
void make_car(CarSetup& c) {
    c.lib.files[c.wheel] = make_wheel();
    Scene author;
    const Entity car = author.create("Car");
    auto fl = instantiate(author, c.lib.files[c.wheel], c.wheel, {.parent = car, .position = Vec3{-1, 0, 1}, .name = "FL"});
    auto fr = instantiate(author, c.lib.files[c.wheel], c.wheel, {.parent = car, .position = Vec3{1, 0, 1}, .name = "FR"});
    REQUIRE(fl);
    REQUIRE(fr);
    const Entity fr_hub = child_named(author, *fr, "Hub");
    author.world().get<LightComponent>(fr_hub)->intensity = 5.0f;
    CHECK(mark_override(author, fr_hub, "Light", c.lib.files[c.wheel]));
    c.lib.files[c.car] = make_prefab(author, car);
}

} // namespace

TEST_CASE("prefab nested: instances inside a prefab stay linked and keep their overrides") {
    CarSetup c;
    make_car(c);
    const Prefab& car = c.lib.files[c.car];
    CHECK(car.has_links());
    CHECK_FALSE(car.is_variant());
    REQUIRE(car.dependencies().size() == 1);
    CHECK(car.dependencies()[0] == c.wheel);
    CHECK(prefab_to_json(car)["version"].as_int() == 2);
    // The nested root keeps its link and the override made by the car.
    Value fr;
    for (std::size_t i = 0; i < car.entities.size(); ++i)
        if (car.entities[i]["name"].as_string() == "FR") fr = car.entities[i];
    CHECK(fr["name"].as_string() == "FR");
    REQUIRE(fr["components"].find("PrefabInstance"));
    CHECK(fr["components"]["PrefabInstance"]["prefab"].as_string() == c.wheel.to_string());
    CHECK(fr["components"]["PrefabInstance"]["overrides"].size() == 1);
    CHECK(fr["components"]["PrefabInstance"]["overrides"][0]["component"].as_string() == "Light");

    // Round trip through a file.
    const auto dir = std::filesystem::temp_directory_path() / ("gamut_nested_" + Uuid::generate().to_string().substr(0, 8));
    REQUIRE(save_prefab_file(car, dir / "car.vprefab").ok());
    auto loaded = load_prefab_file(dir / "car.vprefab");
    REQUIRE(loaded);
    CHECK(loaded->entities == car.entities);
    CHECK(loaded->migrations.empty());
    std::filesystem::remove_all(dir);

    // The wheel changes: brighter hub, a new Bolt part. The car follows, except the override.
    {
        Scene s;
        auto w = instantiate(s, c.lib.files[c.wheel], c.wheel, {.uuid = Uuid::generate()});
        REQUIRE(w);
        s.world().get<LightComponent>(child_named(s, *w, "Hub"))->intensity = 2.0f;
        s.create("Bolt", *w);
        auto applied = apply_instance(s, *w, c.lib.files[c.wheel], c.wheel, c.lib.loader());
        REQUIRE(applied);
        c.lib.files[c.wheel] = *applied;
    }
    const Prefab resolved = c.lib.resolved(c.car);

    // Instantiate the car: one flat instance whose wheel roots are marked as nested roots.
    Scene game;
    auto inst = instantiate(game, resolved, c.car, {.position = Vec3{0, 0, 10}});
    REQUIRE(inst);
    const Entity fl_e = child_named(game, *inst, "FL");
    const Entity fr_e = child_named(game, *inst, "FR");
    REQUIRE_FALSE(fl_e.is_null());
    REQUIRE_FALSE(fr_e.is_null());
    CHECK(light(game, child_named(game, fl_e, "Hub")) == doctest::Approx(2.0f));
    CHECK(light(game, child_named(game, fr_e, "Hub")) == doctest::Approx(5.0f)); // the car's override
    CHECK_FALSE(child_named(game, fl_e, "Bolt").is_null());
    CHECK_FALSE(child_named(game, fr_e, "Bolt").is_null());
    CHECK_FALSE(game.world().has<PrefabInstance>(fl_e));
    REQUIRE(game.world().get<PrefabPart>(fl_e));
    CHECK(game.world().get<PrefabPart>(fl_e)->prefab == c.wheel);
    CHECK(game.world().get<PrefabPart>(child_named(game, fl_e, "Hub"))->prefab.is_nil());
    CHECK(instance_root(game, child_named(game, fl_e, "Bolt")) == *inst);
    CHECK(game.world().get<Transform>(fl_e)->position.x == doctest::Approx(-1.0f));

    // A scene override on the left hub wins over both prefab levels.
    const Entity fl_hub = child_named(game, fl_e, "Hub");
    game.world().get<LightComponent>(fl_hub)->intensity = 9.0f;
    CHECK(mark_override(game, fl_hub, "Light", resolved));
    c.lib.files[c.wheel] = make_wheel(3.0f); // Bolt removed again, hub 3
    const Prefab resolved2 = c.lib.resolved(c.car);
    auto n = update_instances(game, c.car, resolved2);
    REQUIRE(n);
    CHECK(*n == 1);
    CHECK(light(game, child_named(game, fl_e, "Hub")) == doctest::Approx(9.0f));
    CHECK(light(game, child_named(game, fr_e, "Hub")) == doctest::Approx(5.0f));
    CHECK(child_named(game, fl_e, "Bolt").is_null());

    // Levels: the hub comes from the car, then from the wheel; the car overrides FR's light.
    auto levels = prefab_levels(game, child_named(game, fr_e, "Hub"), c.lib.loader());
    REQUIRE(levels);
    REQUIRE(levels->size() == 2);
    CHECK((*levels)[0].asset == c.car);
    CHECK((*levels)[1].asset == c.wheel);
    CHECK((*levels)[1].name == "Wheel");
    REQUIRE((*levels)[0].overrides.size() == 1);
    CHECK((*levels)[0].overrides[0] == "Light");
    CHECK((*levels)[1].overrides.empty());
    auto root_levels = prefab_levels(game, *inst, c.lib.loader());
    REQUIRE(root_levels);
    CHECK(root_levels->size() == 1);
}

TEST_CASE("prefab nested: apply keeps nesting, records inner edits and links added instances") {
    CarSetup c;
    make_car(c);
    Prefab resolved = c.lib.resolved(c.car);
    Scene s;
    auto inst = instantiate(s, resolved, c.car);
    REQUIRE(inst);
    // Edit the left hub without marking an override, add a spare wheel instance under the car.
    const Entity fl = child_named(s, *inst, "FL");
    s.world().get<LightComponent>(child_named(s, fl, "Hub"))->intensity = 7.0f;
    auto spare = instantiate(s, c.lib.resolved(c.wheel), c.wheel, {.parent = *inst, .name = "Spare"});
    REQUIRE(spare);
    auto applied = apply_instance(s, *inst, resolved, c.car, c.lib.loader());
    REQUIRE(applied);
    c.lib.files[c.car] = *applied;
    REQUIRE(applied->dependencies().size() == 1);
    // The spare became a nested part of the car instance in the scene.
    CHECK_FALSE(s.world().has<PrefabInstance>(*spare));
    CHECK(s.world().get<PrefabPart>(*spare)->prefab == c.wheel);
    CHECK(instance_root(s, child_named(s, *spare, "Hub")) == *inst);

    // A wheel change reaches all three wheels; the left hub keeps the edit applied to the car.
    c.lib.files[c.wheel] = make_wheel(4.0f);
    resolved = c.lib.resolved(c.car);
    Scene g;
    auto car2 = instantiate(g, resolved, c.car);
    REQUIRE(car2);
    CHECK(light(g, child_named(g, child_named(g, *car2, "FL"), "Hub")) == doctest::Approx(7.0f));
    CHECK(light(g, child_named(g, child_named(g, *car2, "FR"), "Hub")) == doctest::Approx(5.0f));
    CHECK(light(g, child_named(g, child_named(g, *car2, "Spare"), "Hub")) == doctest::Approx(4.0f));
}

TEST_CASE("prefab nested: apply an override to an inner level and unpack one level") {
    CarSetup c;
    make_car(c);
    Prefab resolved = c.lib.resolved(c.car);
    Scene s;
    auto inst = instantiate(s, resolved, c.car);
    REQUIRE(inst);
    const Entity fr_hub = child_named(s, child_named(s, *inst, "FR"), "Hub");
    s.world().get<LightComponent>(fr_hub)->intensity = 6.0f;
    REQUIRE(mark_override(s, fr_hub, "Light", resolved));
    CHECK_FALSE(apply_override(s, fr_hub, "Light", 2, c.lib.loader())); // no such level
    CHECK_FALSE(apply_override(s, *inst, "Transform", 0, c.lib.loader()));
    auto edits = apply_override(s, fr_hub, "Light", 1, c.lib.loader());
    REQUIRE(edits);
    REQUIRE(edits->size() == 2);
    CHECK_FALSE(is_overridden(s, fr_hub, "Light", resolved)); // the scene override is gone
    for (auto& e : *edits) c.lib.files[e.asset] = e.prefab;
    // The wheel now has 6 and the car no longer overrides it: every hub shows 6.
    CHECK(c.lib.files[c.wheel].entities[1]["components"]["Light"]["intensity"].as_float() == doctest::Approx(6.0f));
    resolved = c.lib.resolved(c.car);
    REQUIRE(update_instance(s, *inst, resolved).ok());
    CHECK(light(s, child_named(s, child_named(s, *inst, "FL"), "Hub")) == doctest::Approx(6.0f));
    auto levels = prefab_levels(s, fr_hub, c.lib.loader());
    REQUIRE(levels);
    CHECK((*levels)[0].overrides.empty());

    // Unpacking the car keeps the wheels as instances of the wheel prefab.
    const PrefabLoader load = c.lib.loader();
    const Entity fl = child_named(s, *inst, "FL");
    const Entity fl_hub = child_named(s, fl, "Hub");
    s.world().get<LightComponent>(fl_hub)->intensity = 1.5f;
    REQUIRE(mark_override(s, fl_hub, "Light", resolved));
    unpack_instance(s, *inst, resolved, &load);
    CHECK_FALSE(s.world().has<PrefabInstance>(*inst));
    REQUIRE(s.world().get<PrefabInstance>(fl));
    CHECK(s.world().get<PrefabInstance>(fl)->prefab == c.wheel);
    CHECK(instance_root(s, fl_hub) == fl);
    CHECK(is_overridden(s, fl_hub, "Light", c.lib.files[c.wheel])); // moved to the wheel instance
}

TEST_CASE("prefab nested: apply one field to a level keeps the other field overrides (ADR-0299)") {
    CarSetup c;
    make_car(c);
    Prefab resolved = c.lib.resolved(c.car);
    Scene s;
    auto inst = instantiate(s, resolved, c.car);
    REQUIRE(inst);
    const Entity fl_hub = child_named(s, child_named(s, *inst, "FL"), "Hub");
    auto* l = s.world().get<LightComponent>(fl_hub);
    const float wheel_range = l->range;
    l->intensity = 6.0f;
    l->range = wheel_range + 9.0f;
    REQUIRE(mark_override(s, fl_hub, "Light", resolved, "intensity"));
    REQUIRE(mark_override(s, fl_hub, "Light", resolved, "range"));
    CHECK_FALSE(apply_override(s, fl_hub, "Light", 1, c.lib.loader(), "nope")); // no such field
    // Apply the intensity to the wheel (level 1) from the FL hub (the car overrides only FR's whole
    // Light): written to the car and the wheel, the range stays the scene's own override.
    auto edits = apply_override(s, fl_hub, "Light", 1, c.lib.loader(), "intensity");
    REQUIRE(edits);
    REQUIRE(edits->size() == 2);
    CHECK_FALSE(is_field_overridden(s, fl_hub, "Light", "intensity", resolved));
    CHECK(is_field_overridden(s, fl_hub, "Light", "range", resolved));
    for (auto& e : *edits) c.lib.files[e.asset] = e.prefab;
    const Value& wheel_light = c.lib.files[c.wheel].entities[1]["components"]["Light"];
    CHECK(wheel_light["intensity"].as_float() == doctest::Approx(6.0f));
    CHECK(wheel_light["range"].as_float() == doctest::Approx(wheel_range)); // untouched
    resolved = c.lib.resolved(c.car);
    REQUIRE(update_instance(s, *inst, resolved).ok());
    Scene g;
    auto car2 = instantiate(g, resolved, c.car); // another car
    REQUIRE(car2);
    const Entity other_hub = child_named(g, child_named(g, *car2, "FL"), "Hub");
    CHECK(light(g, other_hub) == doctest::Approx(6.0f));
    CHECK(light(s, child_named(s, child_named(s, *inst, "FR"), "Hub")) == doctest::Approx(5.0f)); // the car's own
    CHECK(g.world().get<LightComponent>(other_hub)->range == doctest::Approx(wheel_range));
    const Entity fl2 = child_named(s, child_named(s, *inst, "FL"), "Hub");
    CHECK(s.world().get<LightComponent>(fl2)->range == doctest::Approx(wheel_range + 9.0f));

    // Apply the range to the car only (level 0): the car records a field override of the wheel.
    edits = apply_override(s, fl2, "Light", 0, c.lib.loader(), "range");
    REQUIRE(edits);
    REQUIRE(edits->size() == 1);
    for (auto& e : *edits) c.lib.files[e.asset] = e.prefab;
    auto levels = prefab_levels(s, fl2, c.lib.loader());
    REQUIRE(levels);
    REQUIRE(levels->size() == 2);
    CHECK((*levels)[0].overrides == std::vector<std::string>{"Light"});
    CHECK(c.lib.files[c.wheel].entities[1]["components"]["Light"]["range"].as_float() == doctest::Approx(wheel_range));
    // A later wheel intensity change still reaches the car: only the range is the car's own.
    {
        Value wheel_ent = c.lib.files[c.wheel].entities[1];
        Value comps = wheel_ent["components"];
        Value lt = comps["Light"];
        lt.set("intensity", 2.0f);
        comps.set("Light", lt);
        wheel_ent.set("components", comps);
        c.lib.files[c.wheel].entities.as_array()[1] = wheel_ent;
    }
    resolved = c.lib.resolved(c.car);
    REQUIRE(update_instance(s, *inst, resolved).ok());
    const Entity fl3 = child_named(s, child_named(s, *inst, "FL"), "Hub");
    CHECK(light(s, fl3) == doctest::Approx(2.0f));
    CHECK(s.world().get<LightComponent>(fl3)->range == doctest::Approx(wheel_range + 9.0f));
}

TEST_CASE("prefab variants: base changes flow in except overridden components") {
    Library lib;
    const Uuid coin = Uuid::generate();
    const Uuid gold = Uuid::generate();
    {
        Scene s;
        const Entity r = s.create("Coin");
        s.world().add<LightComponent>(r).intensity = 3.0f;
        s.world().add<MeshRendererComponent>(r).primitive = "sphere";
        s.create("Sparkle", r);
        lib.files[coin] = make_prefab(s, r);
    }
    auto variant = make_variant(lib.files[coin], coin);
    REQUIRE(variant);
    CHECK(variant->name == "Coin Variant");
    CHECK(variant->is_variant());
    CHECK(variant->base() == coin);
    CHECK(prefab_to_json(*variant)["version"].as_int() == 2);
    CHECK_FALSE(make_variant(lib.files[coin], Uuid{}));
    lib.files[gold] = *variant;

    // Edit the variant through an instance: brighter light, an extra child.
    Prefab resolved = lib.resolved(gold);
    Scene s;
    auto inst = instantiate(s, resolved, gold);
    REQUIRE(inst);
    s.world().get<LightComponent>(*inst)->intensity = 8.0f;
    s.create("Glow", *inst);
    auto applied = apply_instance(s, *inst, resolved, gold, lib.loader());
    REQUIRE(applied);
    CHECK(applied->base() == coin);
    lib.files[gold] = *applied;
    const Value& ov = applied->entities[0]["components"]["PrefabInstance"]["overrides"];
    REQUIRE(ov.size() == 1);
    CHECK(ov[0]["component"].as_string() == "Light");
    CHECK(ov[0]["field"].as_string() == "intensity"); // only the edited field (ADR-0292)

    // The base changes: the mesh change reaches the variant, its light stays.
    {
        Scene b;
        auto r = instantiate(b, lib.files[coin], coin, {.uuid = Uuid::generate()});
        REQUIRE(r);
        b.world().get<LightComponent>(*r)->intensity = 4.0f;
        b.world().get<LightComponent>(*r)->shadows = false;
        b.world().get<MeshRendererComponent>(*r)->primitive = "cube";
        lib.files[coin] = apply_instance(b, *r, lib.files[coin]);
    }
    resolved = lib.resolved(gold);
    Scene g;
    auto v = instantiate(g, resolved, gold);
    REQUIRE(v);
    CHECK(g.world().get<MeshRendererComponent>(*v)->primitive == "cube");
    CHECK(light(g, *v) == doctest::Approx(8.0f));
    CHECK_FALSE(g.world().get<LightComponent>(*v)->shadows); // the base's other Light fields still flow in
    CHECK_FALSE(child_named(g, *v, "Sparkle").is_null());
    CHECK_FALSE(child_named(g, *v, "Glow").is_null());
    // The variant's levels: the variant, then the coin.
    auto levels = prefab_levels(g, child_named(g, *v, "Sparkle"), lib.loader());
    REQUIRE(levels);
    REQUIRE(levels->size() == 2);
    CHECK((*levels)[1].asset == coin);
    auto dep = prefab_depends_on(gold, coin, lib.loader());
    REQUIRE(dep);
    CHECK(*dep);
    CHECK_FALSE(*prefab_depends_on(coin, gold, lib.loader()));

    // Unpacking a variant instance leaves an instance of the base.
    unpack_instance(g, *v, resolved);
    REQUIRE(g.world().get<PrefabInstance>(*v));
    CHECK(g.world().get<PrefabInstance>(*v)->prefab == coin);
}

TEST_CASE("prefab nested: files without links round-trip byte for byte as version 1") {
    const Prefab wheel = make_wheel();
    CHECK_FALSE(wheel.has_links());
    const Value doc = prefab_to_json(wheel);
    CHECK(doc["version"].as_int() == 1);
    const std::string text = json::stringify(doc) + "\n";
    auto parsed = json::parse(text);
    REQUIRE(parsed);
    auto p = parse_prefab(*parsed);
    REQUIRE(p);
    CHECK(p->migrations.empty());
    CHECK(json::stringify(prefab_to_json(*p)) + "\n" == text);
    Library lib;
    auto r = resolve_prefab(*p, lib.loader());
    REQUIRE(r);
    CHECK(json::stringify(prefab_to_json(*r)) + "\n" == text);
    // A newer version is still refused.
    Value newer = doc;
    newer.set("version", 3);
    CHECK_FALSE(parse_prefab(newer));
}

TEST_CASE("prefab nested: reference cycles are rejected") {
    Library lib;
    const Uuid a = Uuid::generate();
    const Uuid b = Uuid::generate();
    lib.files[a] = make_wheel();
    lib.files[a].name = "A";
    // B contains an instance of A.
    {
        Scene s;
        const Entity r = s.create("B");
        REQUIRE(instantiate(s, lib.files[a], a, {.parent = r}));
        lib.files[b] = make_prefab(s, r);
        lib.files[b].name = "B";
    }
    // Adding an instance of B to A would make A contain itself.
    Scene s;
    auto ai = instantiate(s, lib.resolved(a), a);
    REQUIRE(ai);
    REQUIRE(instantiate(s, lib.resolved(b), b, {.parent = *ai}));
    auto bad = apply_instance(s, *ai, lib.resolved(a), a, lib.loader());
    REQUIRE_FALSE(bad);
    CHECK(bad.error().message.find("cycle") != std::string::npos);
    CHECK(bad.error().message.find("A -> B -> A") != std::string::npos);
    CHECK(s.world().get<PrefabInstance>(*ai)); // the scene instance was left as it was

    // A cycle written by hand into the files is reported when loading.
    {
        Scene t;
        auto x = instantiate(t, lib.files[a], a, {.uuid = Uuid::generate()});
        REQUIRE(x);
        REQUIRE(instantiate(t, lib.resolved(b), b, {.parent = *x}));
        lib.files[a] = make_prefab(t, *x); // root's own instance unpacked; B nested inside
        lib.files[a].name = "A";
    }
    auto r = load_resolved_prefab(a, lib.loader());
    REQUIRE_FALSE(r);
    CHECK(r.error().message.find("cycle") != std::string::npos);
    auto dep = prefab_depends_on(a, a, lib.loader());
    REQUIRE(dep);
    CHECK(*dep);

    // A prefab nested in itself directly.
    Scene u;
    auto w = instantiate(u, make_wheel(), a, {});
    REQUIRE(w);
    lib.files[b] = make_wheel();
    REQUIRE(instantiate(u, lib.files[b], b, {.parent = *w}));
    auto self_nested = apply_instance(u, *w, lib.files[b], b, lib.loader());
    CHECK_FALSE(self_nested); // instance of `a`, applied as b: b would contain b
}

TEST_CASE("prefab nested: a missing base or inner prefab keeps the cached content") {
    Library lib;
    const Uuid coin = Uuid::generate();
    const Uuid variant_id = Uuid::generate();
    lib.files[coin] = make_wheel(2.5f);
    auto v = make_variant(lib.files[coin], coin, "Gold");
    REQUIRE(v);
    lib.files[variant_id] = *v;
    lib.files.erase(coin);
    PrefabResolveReport report;
    auto r = resolve_prefab(*v, lib.loader(), variant_id, &report);
    REQUIRE(r);
    REQUIRE(report.missing.size() == 1);
    CHECK(report.missing[0] == coin);
    REQUIRE(report.problems.size() == 1);
    CHECK(report.problems[0].find("Gold") != std::string::npos);
    Scene s;
    auto e = instantiate(s, *r, variant_id);
    REQUIRE(e);
    CHECK(light(s, child_named(s, *e, "Hub")) == doctest::Approx(2.5f));
    auto levels = prefab_levels(s, child_named(s, *e, "Hub"), lib.loader());
    REQUIRE(levels);
    CHECK(levels->size() == 1); // stops at the last prefab that loads
}

TEST_CASE("prefab nested: deleting an inner entity removes it everywhere and drops its overrides") {
    CarSetup c;
    make_car(c);
    // The wheel loses its hub (the car overrides the hub's light on FR).
    {
        Scene s;
        const Entity w = s.create("Wheel", kNullEntity, fixed("11111111-1111-4111-8111-111111111111"));
        s.world().add<MeshRendererComponent>(w).primitive = "cylinder";
        c.lib.files[c.wheel] = make_prefab(s, w);
    }
    const Prefab resolved = c.lib.resolved(c.car);
    Scene g;
    auto car = instantiate(g, resolved, c.car);
    REQUIRE(car);
    const Entity fr = child_named(g, *car, "FR");
    REQUIRE_FALSE(fr.is_null());
    CHECK(child_named(g, fr, "Hub").is_null());
    // The car's FR instance no longer lists an override for the deleted hub.
    for (std::size_t i = 0; i < resolved.entities.size(); ++i)
        if (resolved.entities[i]["name"].as_string() == "FR")
            CHECK(resolved.entities[i]["components"]["PrefabInstance"]["overrides"].size() == 0);
}

namespace {
struct Beacon {
    float power{1.0f};
};
void register_beacon() {
    static bool done = false;
    if (done) return;
    done = true;
    auto& reg = SerializerRegistry::instance();
    reg.add<Beacon>(
        "Beacon",
        [](const Beacon& b) {
            Value v = Value::object();
            v.set("power", b.power);
            return v;
        },
        [](Beacon& b, const Value& v) -> Status {
            b.power = v["power"].as_float(1.0f);
            return {};
        });
    REQUIRE(reg.add_former_name("Beacon", "OldBeacon"));
}
} // namespace

TEST_CASE("prefab nested: overrides recorded under a renamed component keep working") {
    register_beacon();
    Library lib;
    const Uuid inner = Uuid::generate();
    const Uuid outer = Uuid::generate();
    {
        Scene s;
        const Entity r = s.create("Tower");
        s.world().add<Beacon>(r).power = 1.0f;
        (void)s.create("Top", r);
        lib.files[inner] = make_prefab(s, r);
    }
    {
        Scene s;
        const Entity r = s.create("Base");
        auto t = instantiate(s, lib.files[inner], inner, {.parent = r});
        REQUIRE(t);
        const Entity top = child_named(s, *t, "Top");
        s.world().add<Beacon>(top).power = 9.0f;
        REQUIRE(mark_override(s, top, "Beacon", lib.files[inner]));
        lib.files[outer] = make_prefab(s, r);
    }
    // Write the outer prefab as an older build would have: the component and the override use
    // the former name.
    std::string text = json::stringify(prefab_to_json(lib.files[outer]));
    for (std::size_t at = text.find("\"Beacon\""); at != std::string::npos; at = text.find("\"Beacon\"", at + 11))
        text.replace(at, 8, "\"OldBeacon\"");
    auto doc = json::parse(text);
    REQUIRE(doc);
    auto old = parse_prefab(*doc);
    REQUIRE(old);
    CHECK_FALSE(old->migrations.empty()); // the component itself was renamed on load
    lib.files[outer] = *old;
    const Prefab resolved = lib.resolved(outer);
    Scene g;
    auto e = instantiate(g, resolved, outer);
    REQUIRE(e);
    const Entity tower = child_named(g, *e, "Tower");
    REQUIRE_FALSE(tower.is_null());
    const Entity top = child_named(g, tower, "Top");
    REQUIRE(g.world().get<Beacon>(top));
    CHECK(g.world().get<Beacon>(top)->power == doctest::Approx(9.0f)); // the override still applies
}
