// SPDX-License-Identifier: Apache-2.0
// Prefab entities deleted from an instance stay deleted (ADR-0478): updates, nested prefabs,
// variants, revert, restore, unpack and the saved form.
#include "doctest.h"
#include "gamut/scene/prefab.hpp"

#include <ostream>
#include <unordered_map>

using namespace gamut;
using namespace gamut::scene;
using json::Value;
using math::Vec3;

namespace {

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

Uuid fixed(const char* text) {
    Uuid u;
    REQUIRE(Uuid::parse(text, u));
    return u;
}

Entity child_named(const Scene& s, Entity parent, std::string_view name) {
    for (const Entity c : s.children(parent))
        if (s.world().get<Name>(c)->value == name) return c;
    return kNullEntity;
}

std::vector<std::string> child_names(const Scene& s, Entity parent) {
    std::vector<std::string> out;
    for (const Entity c : s.children(parent)) out.push_back(s.world().get<Name>(c)->value);
    return out;
}

// Lamp post: Pole (root) > Arm > Bulb (light), Sign, Base. Fixed local uuids.
Prefab make_post(float bulb = 1.0f, bool with_sign = true) {
    Scene s;
    const Entity pole = s.create("Pole", kNullEntity, fixed("a0000000-0000-4000-8000-000000000001"));
    const Entity arm = s.create("Arm", pole, fixed("a0000000-0000-4000-8000-000000000002"));
    const Entity b = s.create("Bulb", arm, fixed("a0000000-0000-4000-8000-000000000003"));
    s.world().add<LightComponent>(b).intensity = bulb;
    if (with_sign) s.create("Sign", pole, fixed("a0000000-0000-4000-8000-000000000004"));
    s.create("Base", pole, fixed("a0000000-0000-4000-8000-000000000005"));
    return make_prefab(s, pole);
}

void delete_part(Scene& s, Entity e) {
    REQUIRE(mark_removed(s, e));
    s.destroy(e);
}

} // namespace

TEST_CASE("prefab removed: a deleted part and its children stay deleted when the instance updates") {
    const Uuid asset = Uuid::generate();
    Scene s;
    auto root = instantiate(s, make_post(), asset);
    REQUIRE(root);
    delete_part(s, child_named(s, *root, "Arm"));
    CHECK(child_names(s, *root) == std::vector<std::string>{"Sign", "Base"});

    // The prefab changes (brighter bulb): the update keeps Arm and Bulb deleted.
    REQUIRE(update_instance(s, *root, make_post(4.0f)));
    CHECK(child_names(s, *root) == std::vector<std::string>{"Sign", "Base"});
    CHECK(s.world().get<PrefabInstance>(*root)->removed.size() == 1);

    // Listed once (Bulb goes with Arm), by its prefab name.
    const auto listed = removed_parts(s, *root, make_post(4.0f));
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].name == "Arm");
    CHECK(listed[0].part == fixed("a0000000-0000-4000-8000-000000000002"));
}

TEST_CASE("prefab removed: sibling order skips a deleted middle part") {
    const Uuid asset = Uuid::generate();
    Scene s;
    auto root = instantiate(s, make_post(), asset);
    REQUIRE(root);
    delete_part(s, child_named(s, *root, "Sign"));
    REQUIRE(update_instance(s, *root, make_post(2.0f)));
    CHECK(child_names(s, *root) == std::vector<std::string>{"Arm", "Base"});
    const Entity bulb = child_named(s, child_named(s, *root, "Arm"), "Bulb");
    REQUIRE_FALSE(bulb.is_null());
    CHECK(s.world().get<LightComponent>(bulb)->intensity == doctest::Approx(2.0f));
}

TEST_CASE("prefab removed: revert and restore bring parts back with their derived uuids") {
    const Uuid asset = Uuid::generate();
    const Prefab post = make_post();
    Scene s;
    auto root = instantiate(s, post, asset);
    REQUIRE(root);
    const Uuid arm_id = s.uuid(child_named(s, *root, "Arm"));
    delete_part(s, child_named(s, *root, "Arm"));
    delete_part(s, child_named(s, *root, "Base"));

    // Restore one: Base comes back, Arm stays deleted.
    CHECK(restore_removed(s, *root, fixed("a0000000-0000-4000-8000-000000000005")));
    CHECK_FALSE(restore_removed(s, *root, fixed("a0000000-0000-4000-8000-000000000005")));
    REQUIRE(update_instance(s, *root, post));
    CHECK(child_names(s, *root) == std::vector<std::string>{"Sign", "Base"});

    // Revert drops every override and deletion.
    REQUIRE(update_instance(s, *root, post, /*keep_overrides=*/false));
    CHECK(child_names(s, *root) == std::vector<std::string>{"Arm", "Sign", "Base"});
    CHECK(s.uuid(child_named(s, *root, "Arm")) == arm_id);
    CHECK_FALSE(child_named(s, child_named(s, *root, "Arm"), "Bulb").is_null());
    CHECK(s.world().get<PrefabInstance>(*root)->removed.empty());
}

TEST_CASE("prefab removed: only prefab parts can be marked") {
    const Uuid asset = Uuid::generate();
    Scene s;
    auto root = instantiate(s, make_post(), asset);
    REQUIRE(root);
    CHECK_FALSE(mark_removed(s, *root));                        // the root belongs to the instance
    const Entity added = s.create("Added", *root);              // added by the user, not a part
    CHECK_FALSE(mark_removed(s, added));
    const Entity loose = s.create("Loose");
    CHECK_FALSE(mark_removed(s, loose));
    const Entity sign = child_named(s, *root, "Sign");
    CHECK(mark_removed(s, sign));
    CHECK_FALSE(mark_removed(s, sign)); // already recorded
}

TEST_CASE("prefab removed: saved form round-trips and old files still load") {
    const Uuid asset = Uuid::generate();
    Scene s;
    auto root = instantiate(s, make_post(), asset);
    REQUIRE(root);
    // No deletions: no "removed" key, so files written before ADR-0478 stay byte-identical.
    CHECK(s.save_entity(*root)["components"]["PrefabInstance"].find("removed") == nullptr);

    delete_part(s, child_named(s, *root, "Sign"));
    const Value saved = s.save_subtree(*root);
    const Value* rm = saved[0]["components"]["PrefabInstance"].find("removed");
    REQUIRE(rm);
    CHECK(rm->size() == 1);

    Scene t;
    REQUIRE(t.restore_subtree(saved));
    const Entity r2 = t.find(s.uuid(*root));
    REQUIRE_FALSE(r2.is_null());
    REQUIRE(update_instance(t, r2, make_post(3.0f)));
    CHECK(child_names(t, r2) == std::vector<std::string>{"Arm", "Base"});

    // A malformed list is rejected with a message rather than ignored.
    Value bad = saved;
    Value e0 = bad[0];
    Value comps = e0["components"];
    Value pi = comps["PrefabInstance"];
    pi.set("removed", Value("not-a-list"));
    comps.set("PrefabInstance", pi);
    e0.set("components", comps);
    bad.as_array()[0] = e0;
    Scene u;
    CHECK_FALSE(u.restore_subtree(bad));
}

TEST_CASE("prefab removed: a deletion of a part the prefab no longer has is dropped") {
    const Uuid asset = Uuid::generate();
    Scene s;
    auto root = instantiate(s, make_post(), asset);
    REQUIRE(root);
    delete_part(s, child_named(s, *root, "Sign"));
    REQUIRE(update_instance(s, *root, make_post(1.0f, /*with_sign=*/false)));
    CHECK(s.world().get<PrefabInstance>(*root)->removed.empty());
    // If the prefab gets a Sign again, the instance shows it.
    REQUIRE(update_instance(s, *root, make_post()));
    CHECK(child_names(s, *root) == std::vector<std::string>{"Arm", "Sign", "Base"});
}

namespace {
// Street: two Post instances, Left and Right.
struct Street {
    Library lib;
    Uuid post = Uuid::generate();
    Uuid street = Uuid::generate();
    Street() {
        lib.files[post] = make_post();
        Scene a;
        const Entity st = a.create("Street");
        REQUIRE(instantiate(a, lib.files[post], post, {.parent = st, .position = Vec3{-5, 0, 0}, .name = "Left"}));
        REQUIRE(instantiate(a, lib.files[post], post, {.parent = st, .position = Vec3{5, 0, 0}, .name = "Right"}));
        lib.files[street] = make_prefab(a, st);
    }
};
} // namespace

TEST_CASE("prefab removed: deleting inside a nested instance and applying keeps it deleted in the outer prefab") {
    Street w;
    Scene editing;
    auto st = instantiate(editing, w.lib.resolved(w.street), w.street);
    REQUIRE(st);
    const Entity left = child_named(editing, *st, "Left");
    delete_part(editing, child_named(editing, left, "Arm"));
    auto applied = apply_instance(editing, *st, w.lib.resolved(w.street), w.street, w.lib.loader());
    REQUIRE(applied);
    w.lib.files[w.street] = *applied;

    // The post itself changes; the street's Left post still has no arm, Right gets the new bulb.
    w.lib.files[w.post] = make_post(7.0f);
    Scene g;
    auto inst = instantiate(g, w.lib.resolved(w.street), w.street);
    REQUIRE(inst);
    CHECK(child_names(g, child_named(g, *inst, "Left")) == std::vector<std::string>{"Sign", "Base"});
    const Entity rbulb = child_named(g, child_named(g, child_named(g, *inst, "Right"), "Arm"), "Bulb");
    REQUIRE_FALSE(rbulb.is_null());
    CHECK(g.world().get<LightComponent>(rbulb)->intensity == doctest::Approx(7.0f));
}

TEST_CASE("prefab removed: a scene deletion inside a nested part survives updates and moves on unpack") {
    Street w;
    Scene s;
    auto st = instantiate(s, w.lib.resolved(w.street), w.street);
    REQUIRE(st);
    delete_part(s, child_named(s, child_named(s, *st, "Left"), "Sign"));
    w.lib.files[w.post] = make_post(2.0f);
    REQUIRE(update_instance(s, *st, w.lib.resolved(w.street)));
    CHECK(child_names(s, child_named(s, *st, "Left")) == std::vector<std::string>{"Arm", "Base"});
    CHECK(child_names(s, child_named(s, *st, "Right")) == std::vector<std::string>{"Arm", "Sign", "Base"});

    // Unpacking the street makes Left an instance of the post that keeps its Sign deleted.
    const PrefabLoader load = w.lib.loader();
    unpack_instance(s, *st, w.lib.resolved(w.street), &load);
    const Entity left = child_named(s, *st, "Left");
    const PrefabInstance* li = s.world().get<PrefabInstance>(left);
    REQUIRE(li);
    REQUIRE(li->removed.size() == 1);
    CHECK(li->removed[0] == fixed("a0000000-0000-4000-8000-000000000004"));
    REQUIRE(update_instance(s, left, w.lib.files[w.post]));
    CHECK(child_names(s, left) == std::vector<std::string>{"Arm", "Base"});
}

TEST_CASE("prefab removed: a variant can delete a part of its base") {
    Library lib;
    const Uuid base = Uuid::generate();
    lib.files[base] = make_post();
    auto v = make_variant(lib.files[base], base, "Post Without Sign");
    REQUIRE(v);
    const Uuid variant = Uuid::generate();
    lib.files[variant] = *v;
    Scene editing;
    auto r = instantiate(editing, lib.resolved(variant), variant);
    REQUIRE(r);
    delete_part(editing, child_named(editing, *r, "Sign"));
    auto applied = apply_instance(editing, *r, lib.resolved(variant), variant, lib.loader());
    REQUIRE(applied);
    lib.files[variant] = *applied;
    lib.files[base] = make_post(9.0f);
    Scene g;
    auto e = instantiate(g, lib.resolved(variant), variant);
    REQUIRE(e);
    CHECK(child_names(g, *e) == std::vector<std::string>{"Arm", "Base"});
}
