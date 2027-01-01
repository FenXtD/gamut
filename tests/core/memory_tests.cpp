// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/core/memory.hpp"

#include <cstdint>
#include <ostream>
#include <set>

using namespace gamut::memory;

TEST_CASE("arena: alignment, growth and reset") {
    LinearArena arena(1024);
    auto* a = static_cast<std::uint8_t*>(arena.allocate(3, 1));
    auto* b = arena.allocate(16, 16);
    CHECK(reinterpret_cast<std::uintptr_t>(b) % 16 == 0);
    CHECK(a != nullptr);
    void* big = arena.allocate(5000, 8);
    CHECK(big != nullptr);
    CHECK(arena.chunk_count() == 2);
    CHECK(arena.bytes_used() == 3 + 16 + 5000);
    arena.reset();
    CHECK(arena.chunk_count() == 1);
    CHECK(arena.bytes_used() == 0);
    int* ints = arena.allocate_array<int>(100);
    for (int i = 0; i < 100; ++i) ints[i] = i;
    CHECK(ints[99] == 99);
}

TEST_CASE("pool: stable addresses, reuse and live count") {
    struct Obj {
        int v;
        explicit Obj(int x) : v(x) {}
    };
    Pool<Obj, 8> pool;
    std::set<Obj*> ptrs;
    std::vector<Obj*> objs;
    for (int i = 0; i < 20; ++i) {
        objs.push_back(pool.create(i));
        ptrs.insert(objs.back());
    }
    CHECK(ptrs.size() == 20);
    CHECK(pool.live() == 20);
    CHECK(pool.capacity() == 24);
    for (int i = 0; i < 20; ++i) CHECK(objs[static_cast<std::size_t>(i)]->v == i);
    Obj* freed = objs[5];
    pool.destroy(freed);
    CHECK(pool.live() == 19);
    Obj* reused = pool.create(99);
    CHECK(reused == freed);
    CHECK(reused->v == 99);
}

namespace {
#if defined(_MSC_VER)
__declspec(noinline)
#else
[[gnu::noinline]]
#endif
std::size_t capture_here(void** frames, std::size_t max) { return capture_stack(frames, max); }
} // namespace

TEST_CASE("allocation sites: capture, merge and order by sampled bytes") {
    reset_allocation_sites();
    CHECK(allocation_sites().empty());
    void* a[2] = {reinterpret_cast<void*>(0x1000), reinterpret_cast<void*>(0x2000)};
    void* b[3] = {reinterpret_cast<void*>(0x3000), reinterpret_cast<void*>(0x2000), reinterpret_cast<void*>(0x4000)};
    detail::record_allocation_sample(a, 2, 100);
    detail::record_allocation_sample(b, 3, 150);
    detail::record_allocation_sample(a, 2, 100);
    auto sites = allocation_sites();
    REQUIRE(sites.size() == 2);
    CHECK(sites[0].bytes == 200);
    CHECK(sites[0].samples == 2);
    CHECK(sites[0].frames.size() == 2);
    CHECK(sites[1].bytes == 150);
    CHECK(allocation_sites(1).size() == 1);
    CHECK(!allocation_site_name(sites[0]).empty());
    reset_allocation_sites();
    CHECK(allocation_sites().empty());
}

TEST_CASE("allocation sites: sampling stays off until set and stack capture works") {
    CHECK(allocation_sampling() == 0);
    reset_allocation_sites();
    detail::maybe_sample_allocation(1 << 20);
    CHECK(allocation_sites().empty());
    set_allocation_sampling(4096);
    CHECK(allocation_sampling() == 4096);
    set_allocation_sampling(0);
    void* frames[16];
    const std::size_t n = capture_here(frames, 16);
#if !defined(__EMSCRIPTEN__)
    CHECK(n > 0);
    if (n) CHECK(!describe_frame(frames[0]).empty());
#else
    CHECK(n == 0);
#endif
}

TEST_CASE("process memory: resident and peak bytes from the OS (ADR-1200)") {
    const ProcessMemory before = process_memory();
#if defined(__linux__) || defined(_WIN32) || defined(__APPLE__)
    CHECK(before.resident_bytes > 0);
#endif
    CHECK(before.peak_resident_bytes >= before.resident_bytes);
    // Touching 64 MB raises the peak by most of it.
    {
        std::vector<std::uint8_t> big(64u << 20);
        for (std::size_t i = 0; i < big.size(); i += 4096) big[i] = static_cast<std::uint8_t>(i);
        const ProcessMemory during = process_memory();
#if defined(__linux__) || defined(_WIN32)
        // (macOS may compress or not yet count fresh pages, so only the ordering is checked there.)
        CHECK(during.peak_resident_bytes >= before.resident_bytes + (32u << 20));
#endif
        CHECK(during.peak_resident_bytes >= during.resident_bytes);
    }
    CHECK(format_megabytes(0) == "0.0 MB");
    CHECK(format_megabytes(123'456'789) == "123.5 MB");
}
