// SPDX-License-Identifier: Apache-2.0
// Environment queries (ADR-0460): pick the best nearby position for an AI by generating candidate
// points and filtering and scoring them, like Unreal's EQS but as plain data.
//
//     { "type": "query", "key": "cover",
//       "generator": "ring", "around": "self", "radius": 10, "rings": 3, "per_ring": 12,
//       "tests": [
//         { "test": "visible",   "from": "target", "want": false },          // hidden from the target
//         { "test": "reachable" },                                            // on a navmesh path
//         { "test": "distance",  "from": "target", "min": 4, "prefer": "near" },
//         { "test": "distance",  "from": "self",   "prefer": "near", "weight": 0.5 } ] }
//
// Generators: "ring" (concentric rings around `around`, plus its centre), "grid" (square grid
// of `spacing` inside `radius`) or "tagged" (the positions of entities whose tags match `tag`
// within `radius`, nearest first: authored cover points, pickups, ADR-1190). `around` and every test's `from` are "self" or a blackboard key
// holding a position or an entity. The "angle" test (ADR-1190) measures, at `from`, the angle in
// degrees between the candidate and `toward` (0 = straight toward it, 180 = directly behind),
// in the ground plane: { "test": "angle", "from": "target", "toward": "self", "min": 60 } keeps
// flanking points away from the line between them. The "facing" test (ADR-1233) measures the
// ground-plane angle between the way `from` (self or an entity key) faces (+Z) and the candidate:
// { "test": "facing", "from": "target", "min": 120 } keeps points behind the target.
// Filters drop a candidate; scoring tests add
// weight * normalised score (0..1 over the surviving candidates), and the highest total wins, ties
// going to the earlier candidate so results are deterministic.
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"

#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::ai {

enum class QueryGenerator : std::uint8_t { Ring, Grid, Tagged };
enum class QueryTestKind : std::uint8_t { Distance, Visible, Reachable, Angle, Facing };
enum class QueryPrefer : std::uint8_t { None, Near, Far };

struct QueryTest {
    QueryTestKind kind{QueryTestKind::Distance};
    std::string from{"self"}; // "self" or a blackboard key (position or entity)
    std::string toward{"self"}; // Angle: the direction the angle is measured from
    float min{0.0f};          // Distance (and Reachable path length) filter, metres; Angle: degrees
    float max{std::numeric_limits<float>::infinity()};
    bool want{true};          // Visible: true keeps points `from` can see, false keeps hidden ones
    QueryPrefer prefer{QueryPrefer::None}; // Distance, Reachable (path length): scoring
    float weight{1.0f};
    friend bool operator==(const QueryTest&, const QueryTest&) = default;
};

struct EnvQuery {
    QueryGenerator generator{QueryGenerator::Ring};
    std::string around{"self"};
    float radius{8.0f};
    std::uint32_t rings{2};     // Ring
    std::uint32_t per_ring{8};  // Ring: points on the outer ring (inner rings get proportionally fewer)
    float spacing{2.0f};        // Grid
    std::string tag;            // Tagged: a tag query ("Cover", "Pickup.Health")
    float eye_height{1.6f};     // Visible: rays go from `from` + eye height to candidate + eye height
    bool project{true};         // snap candidates to the navmesh (dropped when no navmesh point is near)
    // Time slicing (ADR-1167): candidates tested per tick by a query node, 0 = all in one tick.
    // A sliced query keeps the node Running until it has tested them all; the positions of
    // `around` and every test's `from` are taken when it starts, unless `restart_distance` is set.
    std::uint32_t per_tick{0};
    // Sliced queries only (ADR-1612): when `around` or a test's `from` has moved farther than
    // this from where the run started, the run starts over from the new positions (at most
    // kMaxRestarts times, then it finishes from the positions it has). 0 = never.
    float restart_distance{0.0f};
    std::vector<QueryTest> tests;
    friend bool operator==(const EnvQuery&, const EnvQuery&) = default;

    static constexpr std::uint32_t kMaxCandidates = 1024;
    static constexpr std::uint32_t kMaxRestarts = 8;
};

// Parses the query fields of a `"type": "query"` node (or a script table converted to JSON).
// `path` prefixes error messages.
[[nodiscard]] Result<EnvQuery> query_from_json(const json::Value& v, std::string_view path = "query");
// Writes the fields that differ from the defaults (tests always), so query_from_json reads it back.
void query_to_json(const EnvQuery& q, json::Value& out);
[[nodiscard]] std::string query_summary(const EnvQuery& q);

// What the query can ask the world. Missing functions make their tests pass (no physics: nothing
// blocks sight; no navmesh: everything is reachable and candidates are not projected).
struct QueryWorld {
    math::Vec3 self;
    // Position of "self" or a blackboard key; nullopt when the key is not set.
    std::function<std::optional<math::Vec3>(std::string_view)> resolve;
    // True when nothing blocks the segment.
    std::function<bool(math::Vec3 from, math::Vec3 to)> line_clear;
    // Closest navmesh point, or nullopt.
    std::function<std::optional<math::Vec3>(math::Vec3)> project;
    // Walking distance along a complete path, or nullopt when there is none.
    std::function<std::optional<float>(math::Vec3 from, math::Vec3 to)> path_length;
    // Ground-plane facing (+Z) of "self" or an entity key, for the Facing test; nullopt when the
    // key holds a position or is not set. Unset: Facing tests pass with 0 degrees.
    std::function<std::optional<math::Vec3>(std::string_view)> facing;
    // Positions of entities whose tags match the query (Tagged generator); none when unset.
    std::function<std::vector<math::Vec3>(std::string_view tag)> tagged;
};

struct QueryItem {
    math::Vec3 position;
    float score{0};
};

struct QueryResult {
    std::vector<QueryItem> items; // candidates that passed every filter, best first
    std::uint32_t generated{0};
    std::uint32_t filtered{0};
    std::vector<math::Vec3> rejected; // candidates a test (or the navmesh) dropped, for debug drawing
    std::string error;            // a referenced key was not set, etc.
    [[nodiscard]] std::optional<math::Vec3> best() const {
        return items.empty() ? std::nullopt : std::optional<math::Vec3>(items.front().position);
    }
};

// Candidate points before projection and tests (exposed for debug drawing and tests).
// `tagged` is the Tagged generator's pool (ignored by the others).
[[nodiscard]] std::vector<math::Vec3> query_candidates(const EnvQuery& q, math::Vec3 center,
                                                       const std::vector<math::Vec3>& tagged = {});
[[nodiscard]] QueryResult run_query(const EnvQuery& q, const QueryWorld& world);

// A query run over several calls (ADR-1167). query_begin resolves `around` and the tests' `from`
// positions and generates the candidates (false with result.error on a missing key; the run is
// then finished). query_step tests up to `budget` more candidates (0 = all that are left; it calls
// query_begin first when the run has not started) and returns true once the run is finished, with
// `result` complete. The world is passed on every call, so its callbacks need not outlive one.
// The same query and budget 0 give exactly run_query's result.
struct QueryProgress {
    struct Survivor {
        math::Vec3 p;
        std::vector<float> raw; // per test: distance or path length
        float score{0};
    };
    std::vector<math::Vec3> points; // candidates
    std::vector<math::Vec3> from;   // per test, resolved at the start
    std::vector<math::Vec3> toward; // per test: Angle position, Facing direction, resolved at the start
    std::vector<Survivor> survivors;
    math::Vec3 center;              // `around` when the run started
    std::uint32_t restarts{0};      // times restart_distance started the run over (ADR-1612)
    std::uint32_t next{0};          // candidates tested so far
    bool started{false}, finished{false};
    QueryResult result;
};
bool query_begin(const EnvQuery& q, const QueryWorld& world, QueryProgress& run);
bool query_step(const EnvQuery& q, const QueryWorld& world, QueryProgress& run, std::uint32_t budget);

} // namespace gamut::ai
