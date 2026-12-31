// SPDX-License-Identifier: Apache-2.0
// Project tests (ADR-0850): discovery, the per-case run loop around the Luau harness, capture
// replays, JUnit XML and the JSON line format.
#include "gamut/project/tests.hpp"

#include "gamut/gameplay/capture.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameplay/input_map.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/script/script.hpp"
#include "gamut/script/test_harness.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <charconv>
#include <format>
#include <system_error>
#include <utility>
#include <vector>

namespace gamut::project {

namespace sfs = std::filesystem;

namespace {

constexpr std::uint64_t kMaxTestFileBytes = 4ull << 20;

bool ends_with(std::string_view s, std::string_view suffix) { return s.size() >= suffix.size() && s.ends_with(suffix); }

double now_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void count(TestRunSummary& s, const TestCaseResult& r) {
    switch (r.status) {
    case TestStatus::Passed: ++s.passed; break;
    case TestStatus::Failed: ++s.failed; break;
    case TestStatus::Skipped: ++s.skipped; break;
    case TestStatus::Error: ++s.errors; break;
    }
}

// Fills location/line from the message ("tests/a.test.luau:12: text") and keeps the bare text.
void locate(TestCaseResult& r) {
    if (auto loc = parse_error_location(r.message)) {
        r.location = loc->file;
        r.line = loc->line;
        r.message = std::move(loc->message); // the location lives in its own fields
    }
}

// The harness reports state as JSON through ScriptHost::eval.
constexpr std::string_view kPollChunk = R"luau(
local h = require("<gamut>/test_harness.luau")
local s = h.state
local q = s.input
s.input = {}
local logs = s.logs
s.logs = {}
return { done = s.done, status = s.status, message = s.message, frames = s.frames, input = q, logs = logs,
         expected_errors = s.expected_errors, allow_errors = s.allow_errors }
)luau";

struct HeldControl {
    gameplay::InputBinding binding;
    std::string text;
    int frames_left{0}; // 0: held until released
    int pad{0};         // gamepad the control went to (t:pad, ADR-1649)
};

void apply(gameplay::ManualInput& in, const gameplay::InputBinding& b, const std::string& text, bool down, int pad) {
    using Kind = gameplay::InputBinding::Kind;
    switch (b.kind) {
    case Kind::Key: in.set_key(text, down); break;
    case Kind::Mouse: in.set_mouse(b.index, down); break;
    case Kind::GamepadButton: in.set_gamepad_button(pad, b.index, down); break;
    case Kind::GamepadAxis: in.set_gamepad_axis(pad, b.index, down ? (b.direction < 0 ? -1.0f : 1.0f) : 0.0f); break;
    }
}

[[nodiscard]] bool is_pad_control(const gameplay::InputBinding& b) {
    return b.kind == gameplay::InputBinding::Kind::GamepadButton || b.kind == gameplay::InputBinding::Kind::GamepadAxis;
}

// Fingers a test has put down (t:touch / t:tap, ADR-1649), in the order they touched.
struct HeldTouch {
    gameplay::Touch touch;
    int frames_left{0}; // 0: down until t:lift
};

void publish_touches(gameplay::ManualInput& in, const std::vector<HeldTouch>& touches) {
    std::vector<gameplay::Touch> out;
    out.reserve(touches.size());
    for (const HeldTouch& h : touches) out.push_back(h.touch);
    in.set_touches(std::move(out));
}

Result<std::string> read_test_file(const fs::Path& root, const std::string& rel) {
    auto file = fs::resolve_under(root, rel);
    if (!file) return std::move(file).error();
    return fs::read_text(*file, kMaxTestFileBytes);
}

// Case names in the order they first appear in the source (Luau tables are unordered).
void source_order(std::vector<std::string>& names, std::string_view source) {
    auto pos = [&](const std::string& n) {
        std::size_t at = 0;
        while ((at = source.find(n, at)) != std::string_view::npos) {
            const bool left = at == 0 || !(std::isalnum(static_cast<unsigned char>(source[at - 1])) || source[at - 1] == '_');
            const std::size_t e = at + n.size();
            const bool right = e >= source.size() || !(std::isalnum(static_cast<unsigned char>(source[e])) || source[e] == '_');
            if (left && right) return at;
            at = e;
        }
        return std::string_view::npos;
    };
    std::stable_sort(names.begin(), names.end(), [&](const std::string& a, const std::string& b) { return pos(a) < pos(b); });
}

std::unordered_map<std::string, std::string> modules_for(const std::string& file, std::string source) {
    std::unordered_map<std::string, std::string> m;
    m.emplace(std::string(script::kTestHarnessModule), std::string(script::test_harness_source()));
    m.emplace(file, std::move(source));
    return m;
}

void attach_harness(scene::Scene& scene, const std::string& file, const std::string& name, int timeout) {
    const scene::Entity e = scene.create(script::kTestHarnessEntity);
    auto& sc = scene.world().add<script::ScriptComponent>(e);
    sc.script = std::string(script::kTestHarnessModule);
    sc.properties = json::Value::object();
    sc.properties.set("module", file);
    sc.properties.set("case", name);
    sc.properties.set("timeout", timeout);
}

// Fails a finished case on the game-script errors raised while it ran (issue #30). Errors that
// contain the text of a `t:expect_error` pattern are consumed; a pattern no error matched fails
// the case. A failed expectation keeps its own message.
void check_script_errors(TestCaseResult& r, const script::ScriptHost& host, std::uint64_t errors_before,
                         const std::vector<std::string>& expected, bool allow_errors) {
    const std::uint64_t raised = host.stats().errors - errors_before;
    const auto& recent = host.recent_errors();
    const std::size_t known = static_cast<std::size_t>(std::min<std::uint64_t>(raised, recent.size()));
    std::vector<bool> matched(expected.size(), false);
    std::uint64_t unexpected = raised - known; // older than the recent-error buffer: cannot be matched
    std::string last;
    for (std::size_t i = recent.size() - known; i < recent.size(); ++i) {
        bool hit = false;
        for (std::size_t k = 0; k < expected.size(); ++k)
            if (!expected[k].empty() && recent[i].find(expected[k]) != std::string::npos) {
                matched[k] = true;
                hit = true;
            }
        if (!hit) {
            ++unexpected;
            last = recent[i];
        }
    }
    if (r.status != TestStatus::Passed) return;
    for (std::size_t k = 0; k < expected.size(); ++k)
        if (!matched[k]) {
            r.status = TestStatus::Failed;
            r.message = std::format("expect_error: no script error containing \"{}\" was raised", expected[k]);
            return;
        }
    if (unexpected == 0 || allow_errors) return;
    r.status = TestStatus::Failed;
    std::string text = last;
    if (auto loc = parse_error_location(last)) { // the script's line, not the test's
        r.location = loc->file;
        r.line = loc->line;
        text = std::format("{} (at {}:{})", loc->message, loc->file, loc->line);
    }
    r.message = std::format("{} script error(s) during the case: {}", unexpected, text);
}

TestCaseResult run_script_case(const fs::Path&, const std::string& file, const std::string& source, const std::string& name,
                               const TestCaseList& list, const TestRunOptions& options, const TestSessionFactory& factory) {
    TestCaseResult r;
    r.file = file;
    r.name = name;
    const double t0 = now_seconds();
    TestSessionRequest req;
    req.scene = list.scene;
    req.virtual_modules = modules_for(file, source);
    auto made = factory(req);
    if (!made) {
        r.status = TestStatus::Error;
        r.message = made.error().message;
        r.seconds = now_seconds() - t0;
        return r;
    }
    TestSession& s = **made;
    const int timeout = list.timeout_frames > 0 ? list.timeout_frames : options.default_timeout_frames;
    // A file's T.fps overrides the run's frame step (ADR-1056).
    const float step = list.fps > 0 ? 1.0f / static_cast<float>(list.fps) : options.frame_seconds;
    attach_harness(s.scene(), file, name, timeout);
    // Script errors raised by the game while the case runs fail it (issue #30). Errors before
    // this point (none: the session is fresh) and those the harness catches itself do not count.
    const std::uint64_t errors_before = s.host().stats().errors;
    std::vector<std::string> expected_errors;
    bool allow_errors = options.allow_script_errors;
    std::vector<HeldControl> held;
    std::vector<HeldTouch> touches;
    int pad = 0; // gamepad that Pad.* controls go to (t:pad, ADR-1649)
    // The harness enforces the per-case frame limit; this guards against a harness that never
    // starts (its entity destroyed by the game every frame, a script error before start).
    const int hard_limit = timeout + 120;
    bool done = false;
    for (int frame = 0; frame < hard_limit && !done; ++frame) {
        if (s.scene().find_by_name(script::kTestHarnessEntity) == scene::kNullEntity)
            attach_harness(s.scene(), file, name, timeout); // a scene transition dropped it
        s.simulation().tick(s.scene(), step);
        s.input().end_frame();
        s.after_tick();
        for (auto it = held.begin(); it != held.end();) { // presses last a fixed number of frames
            bool release = false;
            if (it->frames_left > 0) {
                --it->frames_left;
                release = it->frames_left == 0;
            }
            if (release) {
                apply(s.input(), it->binding, it->text, false, it->pad);
                it = held.erase(it);
            } else {
                ++it;
            }
        }
        const auto lifts = [](HeldTouch& h) {
            if (h.frames_left <= 0) return false; // held until lifted
            --h.frames_left;
            return h.frames_left == 0;
        };
        if (std::erase_if(touches, lifts) > 0)
            publish_touches(s.input(), touches); // taps lift after their frames
        auto st = s.host().eval(kPollChunk, &s.scene(), "test_runner");
        if (!st) {
            r.status = TestStatus::Error;
            r.message = "test harness: " + st.error().message;
            break;
        }
        const json::Value& v = *st;
        r.frames = static_cast<std::uint64_t>(v["frames"].as_int(0));
        if (const auto* ex = v.find("expected_errors"); ex && ex->is_array()) {
            expected_errors.clear();
            for (const auto& e : ex->as_array()) expected_errors.push_back(e.as_string_or(""));
        }
        if (v["allow_errors"].as_bool(false)) allow_errors = true;
        if (const auto* logs = v.find("logs"); logs && logs->is_array())
            for (const auto& l : logs->as_array()) r.logs.push_back(l.as_string_or(""));
        if (const auto* in = v.find("input"); in && in->is_array()) {
            for (const auto& q : in->as_array()) {
                const std::string op = q["op"].as_string_or("");
                // Pointer and text input (ADR-1056): they take effect on the next frame.
                if (op == "mouse_to" || op == "mouse_by") {
                    const math::Vec2 at{static_cast<float>(q["x"].as_number(0)), static_cast<float>(q["y"].as_number(0))};
                    const math::Vec2 from = op == "mouse_by" ? s.input().mouse_position() : math::Vec2{};
                    s.input().set_mouse_position({from.x + at.x, from.y + at.y});
                    continue;
                }
                if (op == "scroll") {
                    s.input().add_mouse_wheel(static_cast<float>(q["value"].as_number(0)));
                    continue;
                }
                if (op == "type") {
                    s.input().add_text(q["text"].as_string_or(""));
                    continue;
                }
                if (op == "compose") { // an IME reading, kept until the next compose
                    const std::string text = q["text"].as_string_or("");
                    s.input().set_composition(text, static_cast<std::size_t>(std::max(0.0, q["cursor"].as_number(0))));
                    continue;
                }
                if (op == "pad") { // later Pad.* controls go to this gamepad (ADR-1649)
                    pad = std::clamp(static_cast<int>(q["value"].as_int(0)), 0, gameplay::kMaxGamepads - 1);
                    continue;
                }
                if (op == "touch" || op == "lift") { // fingers (ADR-1649), from the next frame
                    const auto id = static_cast<std::uint64_t>(std::max(0.0, q["id"].as_number(0)));
                    auto at = std::find_if(touches.begin(), touches.end(), [&](const HeldTouch& h) { return h.touch.id == id; });
                    if (op == "lift") {
                        if (at != touches.end()) touches.erase(at);
                    } else {
                        gameplay::Touch t{.id = id,
                                          .position = {static_cast<float>(q["x"].as_number(0)), static_cast<float>(q["y"].as_number(0))},
                                          .pressure = static_cast<float>(q["pressure"].as_number(1))};
                        const int frames = std::max(0, static_cast<int>(q["frames"].as_int(0)));
                        if (at != touches.end()) *at = {t, frames}; // a move keeps the finger's place
                        else touches.push_back({t, frames});
                    }
                    publish_touches(s.input(), touches);
                    continue;
                }
                const std::string control = q["control"].as_string_or("");
                auto b = gameplay::parse_binding(control);
                if (!b) {
                    r.status = TestStatus::Failed;
                    r.message = std::format("{}(\"{}\"): {}", op, control, b.error().message);
                    done = true;
                    break;
                }
                const int to = is_pad_control(*b) ? pad : 0;
                std::erase_if(held, [&](const HeldControl& h) { return h.text == control && h.pad == to; });
                if (op == "release") {
                    apply(s.input(), *b, control, false, to);
                    continue;
                }
                if (op == "axis") {
                    if (b->kind != gameplay::InputBinding::Kind::GamepadAxis) {
                        r.status = TestStatus::Failed;
                        r.message = std::format("axis(\"{}\"): not a gamepad axis (use Pad.LeftX, Pad.LeftY, Pad.RightX, Pad.RightY or a trigger)", control);
                        done = true;
                        break;
                    }
                    s.input().set_gamepad_axis(to, b->index, static_cast<float>(q["value"].as_number(0)));
                    continue;
                }
                apply(s.input(), *b, control, true, to);
                held.push_back({*b, control, op == "press" ? std::max(1, static_cast<int>(q["frames"].as_int(1))) : 0, to});
            }
            if (done) break;
        }
        if (v["done"].as_bool(false)) {
            done = true;
            r.status = parse_test_status(v["status"].as_string_or("error")).value_or(TestStatus::Error);
            r.message = v["message"].as_string_or("");
        }
    }
    if (!done && r.message.empty()) {
        r.status = TestStatus::Error;
        const auto& errs = s.host().recent_errors();
        r.message = errs.empty() ? std::format("the test harness did not finish within {} frames", hard_limit)
                                 : "the test harness did not run: " + errs.back();
    }
    if (done && (r.status == TestStatus::Passed || r.status == TestStatus::Failed))
        check_script_errors(r, s.host(), errors_before, expected_errors, allow_errors);
    locate(r);
    r.seconds = now_seconds() - t0;
    return r;
}

TestCaseResult run_capture(const fs::Path& root, const std::string& file, const TestRunOptions&, const TestSessionFactory& factory) {
    TestCaseResult r;
    r.file = file;
    r.name = sfs::path(file).filename().string();
    const double t0 = now_seconds();
    auto finish = [&](TestStatus st, std::string msg) {
        r.status = st;
        r.message = std::move(msg);
        r.seconds = now_seconds() - t0;
        return r;
    };
    auto path = fs::resolve_under(root, file);
    if (!path) return finish(TestStatus::Error, path.error().message);
    auto cap = gameplay::Capture::load(*path);
    if (!cap) return finish(TestStatus::Error, cap.error().message);
    TestSessionRequest req;
    req.scene = cap->scene;
    req.seed = cap->seed;
    auto made = factory(req);
    if (!made) return finish(TestStatus::Error, made.error().message);
    TestSession& s = **made;
    gameplay::CaptureReplay replay(*cap);
    const gameplay::InputSource* previous = s.simulation().input;
    s.simulation().input = &replay.input();
    bool diverged = false;
    while (!replay.done()) {
        const float dt = replay.begin_tick();
        s.simulation().tick(s.scene(), dt);
        s.input().end_frame();
        s.after_tick();
        ++r.frames;
        if (!replay.end_tick(s.scene())) {
            diverged = true;
            break;
        }
    }
    s.simulation().input = previous;
    if (diverged || replay.diverged()) return finish(TestStatus::Failed, "replay diverged at " + replay.mismatch());
    const auto errors = s.host().stats().errors;
    if (errors) {
        const auto& errs = s.host().recent_errors();
        finish(TestStatus::Failed, std::format("{} script error(s): {}", errors, errs.empty() ? std::string() : errs.back()));
        locate(r);
        return r;
    }
    return finish(TestStatus::Passed, std::format("{} frames, {} state digests match", replay.frame(), replay.digests_checked()));
}

void xml_escape(std::string& out, std::string_view text) {
    for (const char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20 && c != '\n' && c != '\t' && c != '\r') out += ' ';
            else out += c;
        }
    }
}

} // namespace

std::vector<TestFile> discover_tests(const fs::Path& project_root) {
    std::vector<TestFile> out;
    const fs::Path dir = project_root / "tests";
    std::error_code ec;
    if (!sfs::is_directory(dir, ec)) return out;
    sfs::recursive_directory_iterator it(dir, sfs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const std::string leaf = it->path().filename().string();
        if (!leaf.empty() && leaf[0] == '.') {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        const std::string rel = sfs::relative(it->path(), project_root, ec).generic_string();
        if (ec || rel.empty()) continue;
        if (ends_with(leaf, ".test.luau")) out.push_back({rel, TestFileKind::Script});
        else if (ends_with(leaf, ".vcapture")) out.push_back({rel, TestFileKind::Capture});
    }
    std::sort(out.begin(), out.end(), [](const TestFile& a, const TestFile& b) { return a.path < b.path; });
    return out;
}

const char* to_string(TestStatus status) noexcept {
    switch (status) {
    case TestStatus::Passed: return "passed";
    case TestStatus::Failed: return "failed";
    case TestStatus::Skipped: return "skipped";
    case TestStatus::Error: return "error";
    }
    return "error";
}

std::optional<TestStatus> parse_test_status(std::string_view text) noexcept {
    for (const TestStatus s : {TestStatus::Passed, TestStatus::Failed, TestStatus::Skipped, TestStatus::Error})
        if (text == to_string(s)) return s;
    return std::nullopt;
}

std::optional<ErrorLocation> parse_error_location(std::string_view message) {
    // "<file>:<line>: <text>"; the file may itself contain ':' (Windows drives), so take the
    // first ":<digits>:" whose file part ends in a script extension.
    for (std::size_t at = message.find(':'); at != std::string_view::npos; at = message.find(':', at + 1)) {
        std::size_t e = at + 1;
        while (e < message.size() && std::isdigit(static_cast<unsigned char>(message[e]))) ++e;
        if (e == at + 1 || e >= message.size() || message[e] != ':') continue;
        const std::string_view file = message.substr(0, at);
        if (!(file.ends_with(".luau") || file.ends_with(".vgraph") || file.ends_with(".lua"))) continue;
        int line = 0;
        std::from_chars(message.data() + at + 1, message.data() + e, line);
        std::string_view rest = message.substr(e + 1);
        while (!rest.empty() && rest.front() == ' ') rest.remove_prefix(1);
        // Engine messages are "<what>: <file>:<line>: ..."; only the last path segment matters.
        std::size_t start = file.rfind(": ");
        std::string f(start == std::string_view::npos ? file : file.substr(start + 2));
        return ErrorLocation{std::move(f), line, std::string(rest)};
    }
    return std::nullopt;
}

Result<TestCaseList> list_test_cases(const fs::Path& project_root, const std::string& file, const TestSessionFactory& factory) {
    auto source = read_test_file(project_root, file);
    if (!source) return std::move(source).error();
    TestSessionRequest req;
    req.virtual_modules = modules_for(file, *source);
    auto made = factory(req);
    if (!made) return std::move(made).error();
    TestSession& s = **made;
    const std::string chunk = std::format(R"luau(
local ok, T = pcall(require, "{}")
if not ok then return {{ error = tostring(T) }} end
if type(T) ~= "table" then return {{ error = "a test file must return a table of test functions" }} end
local names = {{}}
for k, v in T do
    if type(k) == "string" and type(v) == "function" and string.sub(k, 1, 5) == "test_" then table.insert(names, k) end
end
return {{ names = names, scene = if type(T.scene) == "string" then T.scene else "", timeout = tonumber(T.timeout) or 0, fps = tonumber(T.fps) or 0 }}
)luau",
                                          file);
    auto v = s.host().eval(chunk, &s.scene(), "test_list");
    if (!v) return std::move(v).error();
    if (const auto* e = v->find("error")) {
        // require() reports the real error (syntax, runtime) to the host; prefer it.
        const auto& errs = s.host().recent_errors();
        return make_error(ErrorCode::ScriptError, errs.empty() ? e->as_string_or("cannot load the test file") : errs.back());
    }
    TestCaseList out;
    if (const auto* n = v->find("names"); n && n->is_array())
        for (const auto& x : n->as_array()) out.cases.push_back(x.as_string_or(""));
    source_order(out.cases, *source);
    out.scene = (*v)["scene"].as_string_or("");
    out.timeout_frames = static_cast<int>((*v)["timeout"].as_int(0));
    if (const double fps = (*v)["fps"].as_number(0); fps > 0) out.fps = std::clamp(fps, 1.0, 1000.0);
    return out;
}

Result<TestRunSummary> run_tests(const fs::Path& project_root, const TestRunOptions& options, const TestSessionFactory& factory,
                                 const TestObserver& observer) {
    std::error_code ec;
    if (!sfs::is_directory(project_root, ec)) return make_error(ErrorCode::NotFound, "not a project folder: " + project_root.string());
    TestRunSummary summary;
    const double t0 = now_seconds();
    std::vector<TestFile> files = discover_tests(project_root);
    if (!options.files.empty()) {
        std::vector<TestFile> chosen;
        for (const auto& want : options.files) {
            const std::string w = sfs::path(want).generic_string();
            const auto it = std::find_if(files.begin(), files.end(), [&](const TestFile& f) { return f.path == w; });
            if (it != files.end()) chosen.push_back(*it);
            else {
                TestCaseResult r{.file = w, .name = "(file)", .status = TestStatus::Error,
                                 .message = "no such test file (expected tests/**/*.test.luau or tests/**/*.vcapture)"};
                count(summary, r);
                if (observer.on_case_end) observer.on_case_end(r);
                summary.results.push_back(std::move(r));
            }
        }
        files = std::move(chosen);
        if (options.stop_on_failure && summary.errors) files.clear();
    }
    auto matches = [&](const std::string& file, const std::string& name) {
        return options.filter.empty() || (file + "::" + name).find(options.filter) != std::string::npos;
    };
    auto record = [&](TestCaseResult r) {
        count(summary, r);
        if (observer.on_case_end) observer.on_case_end(r);
        summary.results.push_back(std::move(r));
        return options.stop_on_failure && (summary.failed || summary.errors);
    };
    for (const TestFile& f : files) {
        if (f.kind == TestFileKind::Capture) {
            const std::string name = sfs::path(f.path).filename().string();
            if (!matches(f.path, name)) continue;
            if (observer.on_case_start) observer.on_case_start(f, name);
            if (record(run_capture(project_root, f.path, options, factory))) break;
            continue;
        }
        // A filter of the form "file::case" names the file part explicitly: other files are not even
        // loaded. Load errors are only reported for files the filter could select.
        const auto sep = options.filter.find("::");
        const std::string file_part = sep == std::string::npos ? std::string() : options.filter.substr(0, sep);
        if (!file_part.empty() && f.path.find(file_part) == std::string::npos) continue;
        const bool report_load = options.filter.empty() || !file_part.empty() || f.path.find(options.filter) != std::string::npos;
        auto source = read_test_file(project_root, f.path);
        auto list = source ? list_test_cases(project_root, f.path, factory) : Result<TestCaseList>(source.error());
        if (!list) {
            TestCaseResult r{.file = f.path, .name = "(load)", .status = TestStatus::Error, .message = list.error().message};
            locate(r);
            if (report_load && record(std::move(r))) break;
            continue;
        }
        if (list->cases.empty()) {
            TestCaseResult r{.file = f.path, .name = "(load)", .status = TestStatus::Error,
                             .message = "no test cases: name test functions test_<something>"};
            if (report_load && record(std::move(r))) break;
            continue;
        }
        bool stop = false;
        for (const std::string& name : list->cases) {
            if (!matches(f.path, name)) continue;
            if (observer.on_case_start) observer.on_case_start(f, name);
            if ((stop = record(run_script_case(project_root, f.path, *source, name, *list, options, factory)))) break;
        }
        if (stop) break;
    }
    summary.seconds = now_seconds() - t0;
    return summary;
}

std::string junit_xml(const TestRunSummary& summary, std::string_view suite_name) {
    std::string out = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    out += "<testsuites name=\"";
    xml_escape(out, suite_name);
    out += std::format("\" tests=\"{}\" failures=\"{}\" errors=\"{}\" skipped=\"{}\" time=\"{:.3f}\">\n", summary.results.size(),
                       summary.failed, summary.errors, summary.skipped, summary.seconds);
    std::vector<std::string> files;
    for (const auto& r : summary.results)
        if (std::find(files.begin(), files.end(), r.file) == files.end()) files.push_back(r.file);
    for (const auto& file : files) {
        std::size_t n = 0, failed = 0, errors = 0, skipped = 0;
        double secs = 0;
        for (const auto& r : summary.results) {
            if (r.file != file) continue;
            ++n;
            failed += r.status == TestStatus::Failed;
            errors += r.status == TestStatus::Error;
            skipped += r.status == TestStatus::Skipped;
            secs += r.seconds;
        }
        out += "  <testsuite name=\"";
        xml_escape(out, file);
        out += std::format("\" tests=\"{}\" failures=\"{}\" errors=\"{}\" skipped=\"{}\" time=\"{:.3f}\">\n", n, failed, errors, skipped, secs);
        for (const auto& r : summary.results) {
            if (r.file != file) continue;
            out += "    <testcase classname=\"";
            xml_escape(out, file);
            out += "\" name=\"";
            xml_escape(out, r.name);
            out += std::format("\" time=\"{:.3f}\"", r.seconds);
            if (!r.location.empty()) {
                out += " file=\"";
                xml_escape(out, r.location);
                out += std::format("\" line=\"{}\"", r.line);
            }
            if (r.status == TestStatus::Passed && r.logs.empty()) {
                out += "/>\n";
                continue;
            }
            out += ">\n";
            const char* tag = r.status == TestStatus::Failed ? "failure" : r.status == TestStatus::Error ? "error" : r.status == TestStatus::Skipped ? "skipped" : nullptr;
            if (tag) {
                out += std::format("      <{} message=\"", tag);
                xml_escape(out, r.message);
                out += "\"/>\n";
            }
            if (!r.logs.empty()) {
                out += "      <system-out>";
                for (const auto& l : r.logs) {
                    xml_escape(out, l);
                    out += '\n';
                }
                out += "</system-out>\n";
            }
            out += "    </testcase>\n";
        }
        out += "  </testsuite>\n";
    }
    out += "</testsuites>\n";
    return out;
}

json::Value to_json(const TestCaseResult& r) {
    json::Value v = json::Value::object();
    v.set("file", r.file);
    v.set("name", r.name);
    v.set("status", to_string(r.status));
    v.set("message", r.message);
    if (!r.location.empty()) {
        v.set("location", r.location);
        v.set("line", r.line);
    }
    v.set("frames", r.frames);
    v.set("seconds", r.seconds);
    if (!r.logs.empty()) {
        json::Value logs = json::Value::array();
        for (const auto& l : r.logs) logs.push(l);
        v.set("logs", std::move(logs));
    }
    return v;
}

Result<TestCaseResult> test_result_from_json(const json::Value& v) {
    if (!v.is_object()) return make_error(ErrorCode::ParseError, "test result: expected an object");
    TestCaseResult r;
    r.file = v["file"].as_string_or("");
    r.name = v["name"].as_string_or("");
    const auto st = parse_test_status(v["status"].as_string_or(""));
    if (r.file.empty() || r.name.empty() || !st) return make_error(ErrorCode::ParseError, "test result: missing file, name or status");
    r.status = *st;
    r.message = v["message"].as_string_or("");
    r.location = v["location"].as_string_or("");
    r.line = static_cast<int>(v["line"].as_int(0));
    r.frames = static_cast<std::uint64_t>(std::max<std::int64_t>(0, v["frames"].as_int(0)));
    r.seconds = v["seconds"].as_number(0.0);
    if (const auto* logs = v.find("logs"); logs && logs->is_array())
        for (const auto& l : logs->as_array()) r.logs.push_back(l.as_string_or(""));
    return r;
}

} // namespace gamut::project
