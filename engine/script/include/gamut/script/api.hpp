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
// Since API 1.16 (ADR-2400) the snapshot also records the Luau signature of every function, method
// and Entity property ("signatures"), and changing one needs a new minor version like an addition.
// Not covered: the fields of returned tables (typed {[string]: any}) and callback arguments.
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/result.hpp"

#include <compare>
#include <filesystem>
#include <cstdint>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::script {

struct ApiVersion {
    std::uint32_t major{0}, minor{0};
    friend constexpr auto operator<=>(const ApiVersion&, const ApiVersion&) = default;
};

// The script API this build of the engine provides.
inline constexpr ApiVersion kScriptApiVersion{1, 19};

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
//    "callbacks": ["fixed_update", "on_click", ...],
//    "signatures": {"scene.find": "(name: string) -> Entity?", "Entity:get": "(component: string) -> ...",
//                   "Entity.position": "vector", ...}}
// Standard Luau libraries are left out (they follow the Luau version, not this API).
[[nodiscard]] Result<json::Value> describe_api();

// The snapshot flattened to symbols: "scene.find", "print", "Entity:get", "Entity.position",
// "Entity.position=" (writable), "Bridge:request", "callback:update".
[[nodiscard]] Result<std::set<std::string>> api_symbols(const json::Value& snapshot);
[[nodiscard]] Result<ApiVersion> snapshot_version(const json::Value& snapshot);

// The Luau type of one symbol (ADR-2400): a function type without `self` for library functions
// and methods ("(name: string, parent: Entity?) -> Entity"), a value type for Entity properties.
struct ApiSignature {
    std::string_view symbol; // "scene.find", "Entity:get", "Entity.position"
    std::string_view type;
};
// Every signature of this build, sorted by symbol.
[[nodiscard]] std::span<const ApiSignature> api_signatures() noexcept;

// Ok when `text` parses as Luau. `definitions` allows `declare` statements (definition files);
// otherwise `text` is parsed as a script. Used on signatures and on luau_definitions() output.
[[nodiscard]] Status check_luau_syntax(std::string_view text, bool definitions, std::string_view chunk = "gamut.d.luau");

// `changed` lists symbols present in both snapshots whose recorded signature differs; snapshots
// older than 1.16 record none, so nothing is compared against them.
struct ApiDiff {
    std::set<std::string> added, removed, changed;
    [[nodiscard]] bool empty() const noexcept { return added.empty() && removed.empty() && changed.empty(); }
};
[[nodiscard]] Result<ApiDiff> diff_api(const json::Value& older, const json::Value& newer);

// Ok when `newer` is a valid successor of `older` under the rules above: removals need a higher
// major, additions and signature changes a higher minor (or major), and versions never go down.
[[nodiscard]] Status check_compatibility(const json::Value& older, const json::Value& newer);

// A Luau definition file (`gamut.d.luau`, ADR-0434) declaring every global, library function,
// Entity/Bridge member of `snapshot` for luau-lsp (`luau-lsp.types.definitionFiles`) and
// `luau-analyze --definitions`, so editors autocomplete the engine API and flag misspelt names.
// Functions and properties use the snapshot's "signatures" (ADR-2400); a snapshot without them
// (before 1.16) gives functions `...any` arguments and an `any` result. The file for the current
// API is checked in as engine/script/api/gamut.d.luau and gamut_script_tests keeps it current.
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
