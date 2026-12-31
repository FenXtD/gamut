// SPDX-License-Identifier: Apache-2.0
// Project tests (ADR-0850): Luau test cases and recorded sessions in a project's `tests/` folder,
// run headless in the real game by `gamut test` and Studio's Test Runner.
//
// Two kinds of test file are found under `<project>/tests/` (any depth):
//   - `*.test.luau`: Luau test modules; every `test_*` function is a case (script/test_harness.hpp
//     describes the API). Each case runs in a freshly loaded scene with the built-in harness.
//   - `*.vcapture`: recorded sessions (`gamut simulate --record`); one case each, which fails at
//     the first frame whose state digest differs from the recording.
//
// The runner does not build the game itself: a TestSessionFactory (the CLI's headless game, or a
// smaller one in unit tests) loads a scene with every system the project uses. Results stream to
// an observer as each case ends and can be written as JUnit XML (CI dashboards) or JSON lines
// (Studio reads `gamut test --json` from a child process).
#pragma once
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/core/result.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace gamut::scene {
class Scene;
}
namespace gamut::script {
class ScriptHost;
}
namespace gamut::gameplay {
class ManualInput;
class Simulation;
} // namespace gamut::gameplay

namespace gamut::project {

enum class TestFileKind : std::uint8_t { Script, Capture };

struct TestFile {
    std::string path; // project-relative, forward slashes ("tests/player.test.luau")
    TestFileKind kind{TestFileKind::Script};
};

// Every test file under `<project_root>/tests`, sorted by path. Hidden folders are skipped.
[[nodiscard]] std::vector<TestFile> discover_tests(const fs::Path& project_root);

enum class TestStatus : std::uint8_t { Passed, Failed, Skipped, Error };
[[nodiscard]] const char* to_string(TestStatus status) noexcept;
[[nodiscard]] std::optional<TestStatus> parse_test_status(std::string_view text) noexcept;

struct TestCaseResult {
    std::string file;  // project-relative test file
    std::string name;  // case name (`test_*` function, or the capture's file name)
    TestStatus status{TestStatus::Passed};
    std::string message;    // failure, skip or error text
    std::string location;   // project-relative file of the failing line ("" when unknown)
    int line{0};            // 1-based line of the failure (0 when unknown)
    std::uint64_t frames{0}; // simulated frames
    double seconds{0.0};     // wall-clock time of the case
    std::vector<std::string> logs; // t:log(...) lines
};

// "tests/a.test.luau:12: expected 3, got 4" -> {"tests/a.test.luau", 12, "expected 3, got 4"}.
struct ErrorLocation {
    std::string file;
    int line{0};
    std::string message;
};
[[nodiscard]] std::optional<ErrorLocation> parse_error_location(std::string_view message);

// One running copy of the game for a test case.
class TestSession {
public:
    virtual ~TestSession() = default;
    [[nodiscard]] virtual scene::Scene& scene() = 0;
    [[nodiscard]] virtual script::ScriptHost& host() = 0;
    [[nodiscard]] virtual gameplay::Simulation& simulation() = 0;
    // The input the simulation reads unless a replay replaces it (controls pressed by tests).
    [[nodiscard]] virtual gameplay::ManualInput& input() = 0;
    // After every tick (and input end_frame): world streaming, network pumps, ...
    virtual void after_tick() {}
};

struct TestSessionRequest {
    std::string scene;      // project-relative scene; empty = the project's startup scene
    std::uint64_t seed{0};  // script random seed (0: the factory's fixed default)
    // Modules the script host must serve from memory (HostOptions::virtual_modules): the harness
    // and the test file being run.
    std::unordered_map<std::string, std::string> virtual_modules;
};

using TestSessionFactory = std::function<Result<std::unique_ptr<TestSession>>(const TestSessionRequest&)>;

struct TestRunOptions {
    // Runs only cases whose "file::name" contains this text (empty: all).
    std::string filter;
    // Only these project-relative files (empty: everything discover_tests finds).
    std::vector<std::string> files;
    int default_timeout_frames{600};
    float frame_seconds{1.0f / 60.0f}; // `gamut test --fps`; a file's T.fps overrides it (ADR-1056)
    bool stop_on_failure{false};
    // Game-script errors raised during a Luau case fail it (issue #30); `gamut test
    // --allow-script-errors` restores the old behaviour while a project migrates.
    bool allow_script_errors{false};
};

struct TestRunSummary {
    std::vector<TestCaseResult> results;
    std::size_t passed{0}, failed{0}, skipped{0}, errors{0};
    double seconds{0.0};
    [[nodiscard]] bool ok() const noexcept { return failed == 0 && errors == 0; }
};

struct TestObserver {
    std::function<void(const TestFile& file, const std::string& name)> on_case_start;
    std::function<void(const TestCaseResult& result)> on_case_end;
};

// The cases a Luau test file defines, in source order (a session is created to evaluate it).
struct TestCaseList {
    std::vector<std::string> cases;
    std::string scene;        // T.scene or empty
    int timeout_frames{0};    // T.timeout or 0
    double fps{0};            // T.fps (frames per simulated second, 1..1000) or 0: the run's frame step (ADR-1056)
};
[[nodiscard]] Result<TestCaseList> list_test_cases(const fs::Path& project_root, const std::string& file,
                                                   const TestSessionFactory& factory);

// Runs the project's tests. Problems with one file (a syntax error, a missing scene) are reported
// as Error results; the run itself only fails when the project folder cannot be read.
[[nodiscard]] Result<TestRunSummary> run_tests(const fs::Path& project_root, const TestRunOptions& options,
                                               const TestSessionFactory& factory, const TestObserver& observer = {});

// JUnit XML (one <testsuite> per file), as read by GitHub, GitLab and Jenkins.
[[nodiscard]] std::string junit_xml(const TestRunSummary& summary, std::string_view suite_name);

// One result as a JSON object, and back (the `gamut test --json` line format).
[[nodiscard]] json::Value to_json(const TestCaseResult& result);
[[nodiscard]] Result<TestCaseResult> test_result_from_json(const json::Value& value);

} // namespace gamut::project
