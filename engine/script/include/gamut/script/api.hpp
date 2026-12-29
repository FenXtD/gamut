// SPDX-License-Identifier: Apache-2.0
// Versioned Luau scripting API (ADR-0155).
//
// The script API is everything a game's scripts can name: the globals Gamut adds to the Luau
// sandbox and their functions, the methods and members of the Entity and Bridge types, and the
// callbacks the engine calls on script instances (`update`, `on_trigger_enter`, ...). It has a
// version MAJOR.MINOR, separate from the engine version:
//
//   - MINOR rises when a symbol is added. Scripts written for 1.2 run on any 1.x host with x >= 2.
//   - MAJOR rises when a symbol is removed or renamed, or a writable Entity member becomes
//     read-only. Scripts for major N do not run on a host of major M != N.
//
// Each released version is frozen as a snapshot under engine/script/api/ (gamut_script_api_<v>.json,
// written by `gamut script-api --write`). The script tests compare the live bindings with the
// newest snapshot and every pair of snapshots with check_compatibility(), so a binding change that
// would break games fails CI unless the version and snapshot are updated in the same commit.
// A project records the API it was written against in gamut.project ("script_api"); hosts refuse
// to run its scripts when the two are incompatible (HostOptions::script_api).
//
// Not covered: argument lists, argument types and the shape of returned tables. Those are kept
// stable by review and the behaviour tests, not by the snapshot.
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/result.hpp"

#include <compare>
#include <filesystem>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::script {

struct ApiVersion {
    std::uint32_t major{0}, minor{0};
    friend constexpr auto operator<=>(const ApiVersion&, const ApiVersion&) = default;
};

// The script API this build of the engine provides.
inline constexpr ApiVersion kScriptApiVersion{1, 13};

// "1" or "1.2" (a missing minor is 0).
[[nodiscard]] Result<ApiVersion> parse_api_version(std::string_view text);
[[nodiscard]] std::string to_string(ApiVersion v);

// True when scripts written for `required` run on a host providing `host`.
[[nodiscard]] constexpr bool api_compatible(ApiVersion required, ApiVersion host) noexcept {
    return required.major == host.major && required.minor <= host.minor;
}
// Ok when compatible; otherwise an error telling the developer which side to upgrade.
[[nodiscard]] Status check_api_requirement(ApiVersion required, ApiVersion host = kScriptApiVersion);

// The live API of this build as a snapshot document:
//   {"format": "gamut.script_api", "version": "1.0",
//    "globals": {"scene": {"find": "function", ...}, "print": "function", ...},
//    "types": {"Entity": {"methods": [...], "properties": {"position": "rw", "id": "r", ...}},
//              "Bridge": {"methods": [...]}},
//    "callbacks": ["fixed_update", "on_click", ...]}
// Standard Luau libraries are left out (they follow the Luau version, not this API).
[[nodiscard]] Result<json::Value> describe_api();

// The snapshot flattened to symbols: "scene.find", "print", "Entity:get", "Entity.position",
// "Entity.position=" (writable), "Bridge:request", "callback:update".
[[nodiscard]] Result<std::set<std::string>> api_symbols(const json::Value& snapshot);
[[nodiscard]] Result<ApiVersion> snapshot_version(const json::Value& snapshot);

struct ApiDiff {
    std::set<std::string> added, removed;
    [[nodiscard]] bool empty() const noexcept { return added.empty() && removed.empty(); }
};
[[nodiscard]] Result<ApiDiff> diff_api(const json::Value& older, const json::Value& newer);

// Ok when `newer` is a valid successor of `older` under the rules above: removals need a higher
// major, additions a higher minor (or major), and versions never go down.
[[nodiscard]] Status check_compatibility(const json::Value& older, const json::Value& newer);

// A Luau definition file (`gamut.d.luau`, ADR-0434) declaring every global, library function,
// Entity/Bridge member of `snapshot` for luau-lsp (`luau-lsp.types.definitionFiles`) and
// `luau-analyze --definitions`, so editors autocomplete the engine API and flag misspelt names.
// The snapshot has no argument lists, so functions take `...any` and return `any`; a few Entity
// properties with an obvious type (valid, name, id, grounded, parent) are typed.
[[nodiscard]] Result<std::string> luau_definitions(const json::Value& snapshot);

// Deprecations (ADR-1187). A deprecated symbol still works for the rest of its major version,
// but the Studio Script Editor (analyze_script) warns where a script names it, and the running game logs
// one warning per VM with the script line the first time it is called. Covers library functions
// ("scene.find"), Entity methods ("Entity:find_child") and, since ADR-1195, Entity properties
// ("Entity.velocity"); the list is empty until something is
// deprecated. Removing a deprecated symbol is still a major version.
struct ApiDeprecation {
    std::string symbol;      // "scene.find", "Entity:find_child", "Entity.velocity"
    std::string since;       // API version it was deprecated in, "1.3"
    std::string replacement; // "scene.get" (optional)
    std::string note;        // why, or how to port (optional)
};
[[nodiscard]] const std::vector<ApiDeprecation>& api_deprecations();
// "scene.find is deprecated since API 1.3; use scene.get instead (note)".
[[nodiscard]] std::string deprecation_message(const ApiDeprecation& d);
namespace detail {
// Replaces the list for tests (and tools that preview a future deprecation); restored on scope exit.
class ScopedApiDeprecations {
public:
    explicit ScopedApiDeprecations(std::vector<ApiDeprecation> list);
    ~ScopedApiDeprecations();
    ScopedApiDeprecations(const ScopedApiDeprecations&) = delete;
    ScopedApiDeprecations& operator=(const ScopedApiDeprecations&) = delete;

private:
    std::vector<ApiDeprecation> saved_;
};
} // namespace detail

// File name of the snapshot for `v` ("gamut_script_api_1.0.json").
[[nodiscard]] std::string snapshot_file_name(ApiVersion v);

// Checks a folder of snapshots (engine/script/api/): every consecutive pair passes
// check_compatibility, the newest has the version of `live` (describe_api()) and exactly its
// symbols. The error names the symbols that differ and the command that fixes the snapshot.
[[nodiscard]] Status check_snapshot_folder(const std::filesystem::path& dir, const json::Value& live);

} // namespace gamut::script
