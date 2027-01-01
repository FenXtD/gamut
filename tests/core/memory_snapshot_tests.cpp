// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/core/memory.hpp"
#include "gamut/core/memory_snapshot.hpp"

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut;
using namespace gamut::memory;

TEST_CASE("memory snapshot: categories, sorting and truncation (ADR-0565)") {
    MemorySnapshot s;
    s.add("Textures", "rock.vtex", 300);
    s.add("Textures", "grass.vtex", 900);
    s.add("Textures", "dirt.vtex", 300);
    s.add("Audio", "music.ogg", 50);
    s.add("Audio", "", 10); // aggregate: counted, not listed
    s.finish(2);
    REQUIRE(s.categories.size() == 2);
    CHECK(s.categories[0].name == "Textures");
    const MemoryCategory* t = s.find("Textures");
    REQUIRE(t != nullptr);
    CHECK(t->bytes == 1500);
    CHECK(t->count == 3);
    REQUIRE(t->items.size() == 2);
    CHECK(t->items[0].name == "grass.vtex");
    CHECK(t->items[1].name == "dirt.vtex"); // ties by name
    CHECK(t->truncated);
    CHECK(s.find("Audio")->bytes == 60);
    CHECK(s.find("Audio")->count == 1);
    CHECK_FALSE(s.find("Audio")->truncated);
    CHECK(s.total() == 1560);
    CHECK(s.find("Meshes") == nullptr);
}

TEST_CASE("memory snapshot: diff reports changed totals and items, largest first") {
    MemorySnapshot a, b;
    a.add("Textures", "rock", 100);
    a.add("Textures", "gone", 40);
    a.add("Meshes", "tree", 500);
    b.add("Textures", "rock", 100);
    b.add("Textures", "new", 1000);
    b.add("Meshes", "tree", 500);
    b.add("Audio", "music", 70);
    a.finish();
    b.finish();
    const auto d = diff(a, b);
    // Textures +960, new +1000, Audio +70, music +70, gone -40; Meshes and rock unchanged.
    REQUIRE(d.size() == 5);
    CHECK(d[0].item == "new");
    CHECK(d[0].delta() == 1000);
    CHECK(d[1].category == "Textures");
    CHECK(d[1].item.empty());
    CHECK(d[1].delta() == 960);
    CHECK(d[2].category == "Audio");
    CHECK(d[2].item.empty()); // category before its item on a tie
    CHECK(d[3].item == "music");
    CHECK(d[4].item == "gone");
    CHECK(d[4].delta() == -40);
    CHECK(diff(a, a).empty());
}

TEST_CASE("memory snapshot: a truncated list never reports a missing item as freed") {
    MemorySnapshot a, b;
    for (int i = 0; i < 4; ++i) a.add("Textures", "t" + std::to_string(i), 100 + i);
    b = a;
    b.add("Textures", "big", 10'000);
    a.finish(4);
    b.finish(4); // t0 drops off b's list
    const auto d = diff(a, b);
    for (const auto& x : d) CHECK(x.item != "t0");
    bool big = false;
    for (const auto& x : d) big = big || (x.item == "big" && x.delta() == 10'000);
    CHECK(big);
}

TEST_CASE("memory snapshot: JSON round trip and validation") {
    MemorySnapshot s;
    s.label = "after load";
    s.frame = 1234;
    s.add("ECS components", "", 4096);
    s.add("GPU textures", "{abc}", 1u << 30);
    s.finish(1);
    const std::string text = json::stringify(to_json(s));
    auto parsed = json::parse(text);
    REQUIRE(parsed);
    auto back = snapshot_from_json(*parsed);
    REQUIRE(back);
    CHECK(back->label == "after load");
    CHECK(back->frame == 1234);
    REQUIRE(back->categories.size() == 2);
    CHECK(back->find("GPU textures")->bytes == (1u << 30));
    CHECK(back->find("GPU textures")->items[0].name == "{abc}");
    CHECK(back->find("ECS components")->count == 0);
    CHECK(diff(s, *back).empty());

    json::Value wrong = to_json(s);
    wrong.set("version", 7);
    CHECK_FALSE(snapshot_from_json(wrong));
    CHECK_FALSE(snapshot_from_json(json::Value::object()));
    CHECK(format_bytes(512) == "512 B");
    CHECK(format_bytes(1536) == "1.5 KiB");
    CHECK(format_bytes(-3.0 * 1024 * 1024) == "-3.0 MiB");
}

TEST_CASE("memory snapshot: sampled allocation sites category") {
    gamut::memory::reset_allocation_sites();
    gamut::memory::MemorySnapshot empty;
    gamut::memory::add_allocation_sites(empty);
    CHECK(empty.find("Heap allocation sites (sampled)") == nullptr);
    void* f[1] = {reinterpret_cast<void*>(0x1234)};
    gamut::memory::detail::record_allocation_sample(f, 1, 4096);
    gamut::memory::MemorySnapshot snap;
    gamut::memory::add_allocation_sites(snap);
    const auto* cat = snap.find("Heap allocation sites (sampled)");
    REQUIRE(cat != nullptr);
    CHECK(cat->bytes == 4096);
    gamut::memory::reset_allocation_sites();
}
