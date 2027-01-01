// SPDX-License-Identifier: Apache-2.0
#include "gamut/ecs/world.hpp"

#include "doctest.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <ostream>
#include <set>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::ecs;

namespace {
struct Position {
    float x{0}, y{0};
};
struct Velocity {
    float x{0}, y{0};
};
struct Tag {};
struct Named {
    std::string name;
};
struct Tracked {
    static inline int live = 0;
    std::unique_ptr<int> payload;
    Tracked() : payload(std::make_unique<int>(7)) { ++live; }
    Tracked(Tracked&& o) noexcept : payload(std::move(o.payload)) { ++live; }
    Tracked& operator=(Tracked&& o) noexcept {
        payload = std::move(o.payload);
        return *this;
    }
    ~Tracked() { --live; }
};
struct alignas(64) Aligned { // exactly 64 bytes: no padding (MSVC C4324)
    float v[16]{};
};
} // namespace

TEST_CASE("ecs: create, destroy and generational handles") {
    World w;
    const Entity a = w.create();
    const Entity b = w.create();
    CHECK(w.alive(a));
    CHECK(w.alive(b));
    CHECK(w.alive_count() == 2);
    w.destroy(a);
    CHECK_FALSE(w.alive(a));
    const Entity c = w.create(); // reuses a's slot with a new generation
    CHECK(c.index == a.index);
    CHECK(c.generation != a.generation);
    CHECK_FALSE(w.alive(a));
    CHECK(w.get<Position>(a) == nullptr);
    w.destroy(a); // stale destroy is a no-op
    CHECK(w.alive(c));
    CHECK(w.alive_count() == 2);
    CHECK_FALSE(w.alive(kNullEntity));
}

TEST_CASE("ecs: add/get/remove moves between archetypes and preserves data") {
    World w;
    const Entity e = w.create();
    w.add<Position>(e, 1.0f, 2.0f);
    w.add<Named>(e, "hero");
    REQUIRE(w.get<Position>(e));
    CHECK(w.get<Position>(e)->y == 2.0f);
    w.add<Velocity>(e, 3.0f, 4.0f);
    CHECK(w.get<Position>(e)->x == 1.0f);
    CHECK(w.get<Named>(e)->name == "hero");
    CHECK(w.get<Velocity>(e)->y == 4.0f);
    w.remove<Position>(e);
    CHECK_FALSE(w.has<Position>(e));
    CHECK(w.get<Named>(e)->name == "hero");
    CHECK(w.get<Velocity>(e)->x == 3.0f);
    // add on existing replaces value
    w.add<Velocity>(e, 9.0f, 9.0f);
    CHECK(w.get<Velocity>(e)->x == 9.0f);
    CHECK(w.components_of(e).size() == 2);
}

TEST_CASE("ecs: swap-remove keeps other entities' rows correct") {
    World w;
    std::vector<Entity> es;
    for (int i = 0; i < 100; ++i) {
        const Entity e = w.create();
        w.add<Position>(e, static_cast<float>(i), 0.0f);
        es.push_back(e);
    }
    for (int i = 0; i < 100; i += 3) w.destroy(es[static_cast<std::size_t>(i)]);
    for (int i = 0; i < 100; ++i) {
        const Entity e = es[static_cast<std::size_t>(i)];
        if (i % 3 == 0) {
            CHECK_FALSE(w.alive(e));
        } else {
            REQUIRE(w.get<Position>(e));
            CHECK(w.get<Position>(e)->x == static_cast<float>(i));
        }
    }
    CHECK(w.count<Position>() == 66);
}

TEST_CASE("ecs: non-trivial component lifetimes are balanced") {
    Tracked::live = 0;
    {
        World w;
        std::vector<Entity> es;
        for (int i = 0; i < 300; ++i) { // forces column growth (moves)
            const Entity e = w.create();
            w.add<Tracked>(e);
            if (i % 2) w.add<Position>(e);
            es.push_back(e);
        }
        CHECK(Tracked::live == 300);
        for (int i = 0; i < 300; i += 5) w.destroy(es[static_cast<std::size_t>(i)]);
        CHECK(Tracked::live == 240);
        for (const Entity e : es) {
            if (w.alive(e)) {
                REQUIRE(w.get<Tracked>(e)->payload);
                CHECK(*w.get<Tracked>(e)->payload == 7);
            }
        }
        w.remove<Tracked>(es[1]);
        CHECK(Tracked::live == 239);
    }
    CHECK(Tracked::live == 0);
}

TEST_CASE("ecs: queries match archetypes incrementally and support exclusion") {
    World w;
    for (int i = 0; i < 10; ++i) {
        const Entity e = w.create();
        w.add<Position>(e, static_cast<float>(i), 0.0f);
        if (i % 2 == 0) w.add<Velocity>(e, 1.0f, 0.0f);
        if (i % 5 == 0) w.add<Tag>(e);
    }
    int moving = 0;
    w.each<Position, Velocity>([&](Position& p, Velocity& v) {
        p.x += v.x;
        ++moving;
    });
    CHECK(moving == 5);
    int still = 0;
    w.each_excluding<Position>(World::Exclude<Velocity>{}, [&](Entity, Position&) { ++still; });
    CHECK(still == 5);
    // New archetype created after the query was cached must be found.
    const Entity late = w.create();
    w.add<Position>(late);
    w.add<Velocity>(late);
    w.add<Named>(late, "late");
    CHECK(w.count<Position, Velocity>() == 6);
    std::set<std::uint32_t> seen;
    w.each<Velocity>([&](Entity e, Velocity&) { seen.insert(e.index); });
    CHECK(seen.size() == 6);
}

TEST_CASE("ecs: deterministic iteration order") {
    auto build = [] {
        World w;
        std::vector<Entity> es;
        for (int i = 0; i < 50; ++i) {
            const Entity e = w.create();
            w.add<Position>(e, static_cast<float>(i), 0.0f);
            if (i % 3 == 0) w.add<Velocity>(e);
            es.push_back(e);
        }
        for (int i = 0; i < 50; i += 7) w.destroy(es[static_cast<std::size_t>(i)]);
        std::vector<float> order;
        w.each<Position>([&](Position& p) { order.push_back(p.x); });
        return order;
    };
    CHECK(build() == build());
}

TEST_CASE("ecs: deferred commands apply after iteration") {
    World w;
    for (int i = 0; i < 20; ++i) w.add<Position>(w.create(), static_cast<float>(i), 0.0f);
    w.each<Position>([&](Entity e, Position& p) {
        if (static_cast<int>(p.x) % 2 == 0) w.commands().destroy(e);
        else w.commands().add<Tag>(e, Tag{});
    });
    w.commands().spawn([](World& world, Entity e) { world.add<Named>(e, "spawned"); });
    CHECK(w.alive_count() == 20);
    w.flush();
    CHECK(w.alive_count() == 11);
    CHECK(w.count<Position, Tag>() == 10);
    CHECK(w.count<Named>() == 1);
}

TEST_CASE("ecs: parallel iteration touches every row exactly once") {
    jobs::JobSystem js(2);
    World w;
    for (int i = 0; i < 20000; ++i) {
        const Entity e = w.create();
        w.add<Position>(e);
        w.add<Velocity>(e, 1.0f, 2.0f);
        if (i % 4 == 0) w.add<Tag>(e);
    }
    std::atomic<int> rows{0};
    w.par_each<Position, Velocity>(js, 256, [&](Position& p, const Velocity& v) {
        p.x += v.x;
        p.y += v.y;
        rows.fetch_add(1, std::memory_order_relaxed);
    });
    CHECK(rows.load() == 20000);
    bool all = true;
    w.each<Position>([&](const Position& p) { all = all && p.x == 1.0f && p.y == 2.0f; });
    CHECK(all);
}

TEST_CASE("ecs: over-aligned components, clone, clear, resources, type-erased access") {
    World w;
    const Entity e = w.create();
    for (int i = 0; i < 40; ++i) w.add<Aligned>(w.create());
    auto& a = w.add<Aligned>(e);
    CHECK(reinterpret_cast<std::uintptr_t>(&a) % 64 == 0);
    w.add<Named>(e, "orig");
    w.add<Position>(e, 5.0f, 6.0f);
    const Entity c = w.clone(e);
    CHECK(w.get<Named>(c)->name == "orig");
    CHECK(w.get<Position>(c)->y == 6.0f);
    w.get<Named>(c)->name = "copy";
    CHECK(w.get<Named>(e)->name == "orig");

    const ComponentId pid = component_id<Position>();
    auto* raw = static_cast<Position*>(w.get_raw(e, pid));
    REQUIRE(raw);
    CHECK(raw->x == 5.0f);
    const Entity f = w.create();
    auto* added = static_cast<Position*>(w.add_raw(f, pid));
    CHECK(added->x == 0.0f);

    struct Gravity {
        float g{-9.81f};
    };
    w.set_resource<Gravity>();
    REQUIRE(w.resource<Gravity>());
    CHECK(w.resource<Gravity>()->g == doctest::Approx(-9.81f));

    ComponentRegistry::instance().set_name(pid, "TestPosition");
    CHECK(ComponentRegistry::instance().find("TestPosition") == pid);

    w.clear();
    CHECK(w.alive_count() == 0);
    CHECK_FALSE(w.alive(e));
    CHECK(w.count<Position>() == 0);
    const Entity g = w.create();
    CHECK(w.alive(g));
}

TEST_CASE("ecs: runtime-defined component") {
    ComponentInfo info;
    info.name = "Dynamic16";
    info.size = 16;
    info.align = 4;
    info.construct = [](void* p) { std::memset(p, 0xAB, 16); };
    info.destroy = [](void*) {};
    info.move_construct = [](void* d, void* s) { std::memcpy(d, s, 16); };
    info.copy_construct = [](void* d, const void* s) { std::memcpy(d, s, 16); };
    const ComponentId id = ComponentRegistry::instance().register_component(info);
    World w;
    const Entity e = w.create();
    auto* bytes = static_cast<std::uint8_t*>(w.add_raw(e, id));
    CHECK(bytes[15] == 0xAB);
    w.add<Position>(e, 1.0f, 1.0f); // move to new archetype keeps the dynamic payload
    CHECK(static_cast<std::uint8_t*>(w.get_raw(e, id))[0] == 0xAB);
    QueryDesc d;
    d.include.set(id);
    std::size_t rows = 0;
    for (const Archetype* a : w.match(d)) rows += a->size();
    CHECK(w.match(d).size() == 2); // {Dynamic16} (now empty) and {Dynamic16, Position}
    CHECK(rows == 1);
}

TEST_CASE("ecs: each_archetype visits non-empty matching archetypes with optional columns") {
    World w;
    for (int i = 0; i < 3; ++i) w.add<Position>(w.create()).x = static_cast<float>(i);
    for (int i = 0; i < 2; ++i) {
        const Entity e = w.create();
        w.add<Position>(e).x = 10.0f + static_cast<float>(i);
        w.add<Velocity>(e).x = 1.0f;
    }
    const Entity empty = w.create();
    w.add<Position>(empty);
    w.add<Tag>(empty);
    w.destroy(empty); // leaves an empty Position+Tag archetype behind
    std::size_t archetypes = 0, rows = 0, with_velocity = 0;
    float sum = 0.0f;
    w.each_archetype<Position>([&](Archetype& a) {
        ++archetypes;
        CHECK(w.iterating());
        CHECK(a.size() > 0);
        const Position* p = a.column_data<Position>();
        const Velocity* v = a.column_data<Velocity>();
        REQUIRE(p != nullptr);
        for (std::size_t r = 0; r < a.size(); ++r) {
            sum += p[r].x;
            if (v) with_velocity += v[r].x > 0.0f ? 1u : 0u;
            ++rows;
        }
    });
    CHECK(archetypes == 2);
    CHECK(rows == 5);
    CHECK(with_velocity == 2);
    CHECK(sum == doctest::Approx(0.0f + 1.0f + 2.0f + 10.0f + 11.0f));
    CHECK_FALSE(w.iterating());
}

TEST_CASE("world: stats report component storage bytes (ADR-0565)") {
    World w;
    const WorldStats empty = w.stats();
    CHECK(empty.component_bytes_used == 0);
    std::vector<Entity> es;
    for (int i = 0; i < 100; ++i) {
        const Entity e = w.create();
        w.add<Position>(e, 1.0f, 2.0f);
        w.add<Velocity>(e, 3.0f, 4.0f);
        es.push_back(e);
    }
    const WorldStats s = w.stats();
    CHECK(s.component_bytes_used == 100 * (sizeof(Position) + sizeof(Velocity)));
    CHECK(s.component_bytes_reserved >= s.component_bytes_used);
    CHECK(s.entity_bytes >= 100 * sizeof(Entity));
    for (int i = 0; i < 50; ++i) w.destroy(es[static_cast<std::size_t>(i)]);
    const WorldStats half = w.stats();
    CHECK(half.component_bytes_used == 50 * (sizeof(Position) + sizeof(Velocity)));
    CHECK(half.component_bytes_reserved >= half.component_bytes_used);
}

TEST_CASE("ecs: plain-data components relocate with memcpy next to non-trivial ones (ADR-0800)") {
    auto& reg = ComponentRegistry::instance();
    CHECK(reg.info(component_id<Position>()).trivial);
    CHECK(reg.info(component_id<Tag>()).trivial);
    CHECK_FALSE(reg.info(component_id<Named>()).trivial);
    CHECK_FALSE(reg.info(component_id<Tracked>()).trivial);

    const int live_before = Tracked::live;
    {
        World w;
        std::vector<Entity> es;
        // Mixed archetypes: grows (reserve), archetype moves (add/remove) and swap-removes all
        // relocate trivial and non-trivial columns side by side.
        for (int i = 0; i < 1000; ++i) {
            const Entity e = w.create();
            w.add<Position>(e, static_cast<float>(i), static_cast<float>(-i));
            w.add<Named>(e).name = "entity number " + std::to_string(i) + " with a heap-allocated name";
            if (i % 2 == 0) w.add<Tracked>(e);
            if (i % 3 == 0) w.add<Velocity>(e, 1.0f, static_cast<float>(i));
            es.push_back(e);
        }
        for (int i = 0; i < 1000; i += 5) w.remove<Position>(es[static_cast<std::size_t>(i)]);
        for (int i = 1; i < 1000; i += 7) w.destroy(es[static_cast<std::size_t>(i)]);
        for (int i = 0; i < 1000; ++i) {
            const Entity e = es[static_cast<std::size_t>(i)];
            if (i % 7 == 1) {
                CHECK_FALSE(w.alive(e));
                continue;
            }
            REQUIRE(w.alive(e));
            REQUIRE(w.get<Named>(e) != nullptr);
            CHECK(w.get<Named>(e)->name == "entity number " + std::to_string(i) + " with a heap-allocated name");
            if (i % 5 == 0) {
                CHECK(w.get<Position>(e) == nullptr);
            } else {
                REQUIRE(w.get<Position>(e) != nullptr);
                CHECK(w.get<Position>(e)->x == static_cast<float>(i));
                CHECK(w.get<Position>(e)->y == static_cast<float>(-i));
            }
            CHECK((w.get<Tracked>(e) != nullptr) == (i % 2 == 0));
            if (const auto* t = w.get<Tracked>(e)) CHECK(*t->payload == 7);
            if (i % 3 == 0) {
                REQUIRE(w.get<Velocity>(e) != nullptr);
                CHECK(w.get<Velocity>(e)->y == static_cast<float>(i));
            }
        }
    }
    CHECK(Tracked::live == live_before);
}

TEST_CASE("ecs: create_with constructs all components in one archetype") {
    Tracked::live = 0;
    {
        World w;
        const Entity ref = w.create();
        w.add<Position>(ref, 1.0f, 2.0f);
        w.add<Named>(ref, "ref");
        const std::uint64_t before = w.structural_version();
        const Entity e = w.create_with(Named{"hero"}, Position{3.0f, 4.0f}, Tracked{});
        CHECK(w.structural_version() > before);
        CHECK(w.alive(e));
        CHECK(w.alive_count() == 2);
        REQUIRE(w.get<Position>(e));
        CHECK(w.get<Position>(e)->x == 3.0f);
        CHECK(w.get<Position>(e)->y == 4.0f);
        CHECK(w.get<Named>(e)->name == "hero");
        REQUIRE(w.get<Tracked>(e)->payload);
        CHECK(Tracked::live == 1);
        CHECK(w.components_of(e).size() == 3);
        // Same signature as sequential adds lands in the same archetype.
        const Entity f = w.create_with(Position{5.0f, 6.0f}, Named{"other"});
        CHECK(w.count<Position, Named>() == 3);
        CHECK(w.get<Named>(f)->name == "other");
        CHECK(w.get<Named>(ref)->name == "ref");
        w.destroy(e);
        CHECK(Tracked::live == 0);
        // Freed slot is reused with a new generation.
        const Entity g = w.create_with(Velocity{7.0f, 8.0f});
        CHECK(g.index == e.index);
        CHECK_FALSE(w.alive(e));
        CHECK(w.get<Velocity>(g)->y == 8.0f);
    }
    CHECK(Tracked::live == 0);
}

// ADR-1302: add<T>(e, value) and create_with(values...) may be given a reference to a component
// stored in the very archetype the entity moves into (or leaves). Constructing the new component
// after the move read that reference after its column had reallocated (or the row had been
// swapped away): a use-after-free, visible here as a moved-from (empty) string.
TEST_CASE("add and create_with copy from components the structural change relocates") {
    World w;
    const std::string long_name(64, 'x'); // heap-allocated, so a moved-from copy is empty
    // Fill the {Named} archetype exactly to its first capacity (16 rows) so the next row grows it.
    std::vector<Entity> named;
    for (int i = 0; i < 16; ++i) {
        const Entity e = w.create();
        w.add<Named>(e, Named{long_name + std::to_string(i)});
        named.push_back(e);
    }
    const Entity fresh = w.create();
    w.add<Named>(fresh, *w.get<Named>(named[3])); // grows {Named} while copying from it
    CHECK(w.get<Named>(fresh)->name == long_name + "3");
    CHECK(w.get<Named>(named[3])->name == long_name + "3");

    // Leaving an archetype swaps its last row into the hole: building the new component from a
    // field of that last row while `mover` leaves {Label} must still see the value.
    struct Label {
        std::string text;
    };
    World v;
    std::vector<Entity> labels;
    for (int i = 0; i < 4; ++i) {
        const Entity e = v.create();
        v.add<Label>(e, Label{long_name + std::to_string(i)});
        labels.push_back(e);
    }
    v.add<Named>(labels[0], v.get<Label>(labels[3])->text); // labels[0] leaves {Label}
    CHECK(v.get<Named>(labels[0])->name == long_name + "3");
    CHECK(v.get<Label>(labels[3])->text == long_name + "3");

    // create_with into an archetype at capacity, copying from a row of it.
    World u;
    std::vector<Entity> rows;
    for (int i = 0; i < 16; ++i) rows.push_back(u.create_with(Named{long_name + std::to_string(i)}));
    const Entity copy = u.create_with(*u.get<Named>(rows[5]));
    CHECK(u.get<Named>(copy)->name == long_name + "5");
    CHECK(u.get<Named>(rows[5])->name == long_name + "5");
}

// ---- declared-access checks (ADR-2303) -------------------------------------------------------

namespace access_check_test { struct Seen { int v{0}; }; struct Hidden { int v{0}; }; template <typename T> struct Wrapped { T v{}; }; }

TEST_CASE("component_short_name drops namespaces, template arguments and MSVC's struct prefix (ADR-2303)") {
    CHECK(component_short_name(typeid(access_check_test::Seen).name()) == "Seen");
    CHECK(component_short_name(typeid(access_check_test::Wrapped<access_check_test::Hidden>).name()) == "Wrapped");
    CHECK(component_short_name("struct gamut::scene::Transform") == "Transform");
    CHECK(component_short_name("class gamut::ai::Brain") == "Brain");
    CHECK(component_short_name("Transform") == "Transform");
    CHECK(component_short_name("script.Health") == "script.Health");
}

TEST_CASE("an access scope records components outside the declared keys (ADR-2303)") {
    using access_check_test::Hidden; using access_check_test::Seen;
    if (!kAccessChecks) { MESSAGE("built without GAMUT_ECS_ACCESS_CHECKS; nothing to check"); return; }
    World w; const Entity e = w.create(); w.add<Seen>(e); w.add<Hidden>(e);
    AccessCheck check({"Seen"});
    {
        const World::AccessScope scope(w, check);
        CHECK(w.get<Seen>(e) != nullptr);
        CHECK(check.undeclared().empty());
        CHECK(w.has<Hidden>(e));
        int n = 0; w.each<Seen, Hidden>([&](Seen&, Hidden&) { ++n; }); CHECK(n == 1);
        const World& cw = w; (void)cw.get<Hidden>(e);
    }
    REQUIRE(check.undeclared().size() == 1); CHECK(check.undeclared()[0] == "Hidden");
    check.clear(); (void)w.get<Hidden>(e);
    World other; const Entity o = other.create(); other.add<Hidden>(o);
    { const World::AccessScope scope(w, check); (void)other.get<Hidden>(o); }
    CHECK(check.undeclared().empty());
    AccessCheck all({"*"});
    { const World::AccessScope scope(w, all); (void)w.get<Hidden>(e); w.each<Hidden>([](Hidden&) {}); }
    CHECK(all.undeclared().empty());
    AccessCheck outer({"Seen"}), inner({"Hidden"});
    { const World::AccessScope a(w, outer); { const World::AccessScope b(w, inner); (void)w.get<Hidden>(e); } (void)w.get<Hidden>(e); }
    CHECK(inner.undeclared().empty()); REQUIRE(outer.undeclared().size() == 1); CHECK(outer.undeclared()[0] == "Hidden");
    struct Renamed { int v{0}; }; w.add<Renamed>(e);
    ComponentRegistry::instance().set_name(component_id<Renamed>(), "access.Renamed");
    AccessCheck by_type({"Renamed"}), by_name({"access.Renamed"}), neither({"Seen"});
    for (AccessCheck* c : {&by_type, &by_name, &neither}) { const World::AccessScope scope(w, *c); (void)w.get<Renamed>(e); }
    CHECK(by_type.undeclared().empty()); CHECK(by_name.undeclared().empty());
    REQUIRE(neither.undeclared().size() == 1); CHECK(neither.undeclared()[0] == "access.Renamed");
}


