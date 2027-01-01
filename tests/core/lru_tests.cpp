// SPDX-License-Identifier: Apache-2.0
// lru_evictions (ADR-1268): oldest idle keys go first, keys in use now are never picked.
#include "gamut/core/lru.hpp"

#include <doctest.h>

#include <ostream>
#include <unordered_map>

using namespace gamut;

TEST_CASE("lru: nothing is evicted below capacity") {
    std::unordered_map<std::uint64_t, int> cache{{1, 0}, {2, 0}};
    std::unordered_map<std::uint64_t, std::uint64_t> used{{1, 1}, {2, 1}};
    CHECK(lru_evictions(cache, used, 5, 3, 2).empty());
}

TEST_CASE("lru: the oldest idle keys are evicted down to keep") {
    std::unordered_map<std::uint64_t, int> cache;
    std::unordered_map<std::uint64_t, std::uint64_t> used;
    for (std::uint64_t k = 0; k < 8; ++k) {
        cache[k * 10] = 0;
        used[k * 10] = 8 - k; // key 70 is the oldest, key 0 the newest
    }
    cache[99] = 0; // never recorded: counts as oldest of all
    const auto out = lru_evictions(cache, used, 9, 8, 6);
    CHECK(out == std::vector<std::uint64_t>{99, 70, 60});
}

TEST_CASE("lru: keys used now are kept even when that leaves the cache over capacity") {
    std::unordered_map<std::uint64_t, int> cache;
    std::unordered_map<std::uint64_t, std::uint64_t> used;
    for (std::uint64_t k = 0; k < 6; ++k) {
        cache[k] = 0;
        used[k] = k < 5 ? 7 : 3; // five in use this frame, one idle
    }
    CHECK(lru_evictions(cache, used, 7, 4, 2) == std::vector<std::uint64_t>{5});
    used[5] = 7;
    CHECK(lru_evictions(cache, used, 7, 4, 2).empty()); // every set is in use: grow, don't thrash
}
