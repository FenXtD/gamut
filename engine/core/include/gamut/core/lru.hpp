// SPDX-License-Identifier: Apache-2.0
#pragma once
// Least-recently-used trimming for caches keyed by a 64-bit value (ADR-1268). The cache records
// the "clock" (a frame number, say) at which each key was last used; lru_evictions() picks the
// keys to drop so the cache shrinks to `keep` entries, oldest first, never touching a key used at
// `now`. A cache whose every entry is in use therefore grows instead of thrashing.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gamut {

// Keys to evict from a cache of `size` entries whose last uses are in `last_used` (keys missing
// from it count as never used). Returns nothing while size < capacity; otherwise as many of the
// oldest keys not used at `now` as it takes to get down to `keep` (<= capacity) entries.
template <typename Cache>
[[nodiscard]] std::vector<std::uint64_t> lru_evictions(const Cache& cache, const std::unordered_map<std::uint64_t, std::uint64_t>& last_used,
                                                       std::uint64_t now, std::size_t capacity, std::size_t keep) {
    std::vector<std::uint64_t> out;
    if (cache.size() < capacity) return out;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> idle; // (last use, key)
    idle.reserve(cache.size());
    for (const auto& entry : cache) {
        const std::uint64_t key = entry.first;
        const auto it = last_used.find(key);
        const std::uint64_t used = it == last_used.end() ? 0 : it->second;
        if (it == last_used.end() || used < now) idle.emplace_back(used, key);
    }
    std::sort(idle.begin(), idle.end());
    const std::size_t target = std::min(keep, capacity);
    std::size_t size = cache.size();
    for (const auto& [used, key] : idle) {
        if (size <= target) break;
        out.push_back(key);
        --size;
    }
    return out;
}

} // namespace gamut
