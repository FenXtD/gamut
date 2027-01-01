// SPDX-License-Identifier: Apache-2.0
// Project tests (ADR-0850): Luau test cases run through the built-in harness in a real script
// host and simulation, recorded-session replays, discovery, JUnit XML and the JSON line format.
#include "doctest.h"
#include "gamut/core/json.hpp"
#include "gamut/gameplay/capture.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/project/tests.hpp"
#include "gamut/scene/scene.hpp"
#include "gamut/script/script.hpp"
#include "gamut/script/test_harness.hpp"

#include <filesystem>
#include <fstream>
#include <ostream>

using namespace gamut;
using namespace gamut::project;
namespace sfs = std::filesystem;

namespace {

struct TempProject {
    sfs::path root;
    TempProject() {
        root = sfs::temp_directory_path() / ("gamut_test_runner_" + Uuid::generate().to_string().substr(0, 8));
        sfs::create_directories(root / "assets" / "scripts");
        sfs::create_directories(root / "scenes");
        sfs::create_directories(root / "tests");
    }
    ~TempProject() {
        std::error_code ec;
        sfs::remove_all(root, ec);
    }
    void write(const std::string& rel, const std::string& text) const {
        const auto p = root / rel;
        sfs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    }
};

// A small game: a scene file loaded into a script host and a simulation with script systems.
class MiniSession final : public TestSession {
public:
    scene::Scene scene_;
    std::unique_ptr<script::ScriptHost> host_;
    gameplay::Simulation sim_;
    gameplay::ManualInput input_;
    scene::Scene& scene() override { return scene_; }
    script::ScriptHost& host() override { return *host_; }
    gameplay::Simulation& simulation() override { return sim_; }
    gameplay::ManualInput& input() override { return input_; }
};

TestSessionFactory mini_factory(const sfs::path& root, int* sessions = nullptr) {
    return [root, sessions](const TestSessionRequest& req) -> Result<std::unique_ptr<TestSession>> {
        auto s = std::make_unique<MiniSession>();
        const std::string rel = req.scene.empty() ? "scenes/main.vscene" : req.scene;
        if (auto st = s->scene_.load_file(root / rel); !st) return st.error();
        script::HostOptions o;
        o.assets_root = root / "assets";
        o.project_root = root;
        o.random_seed = req.seed ? req.seed : 1;
        o.virtual_modules = req.virtual_modules;
        auto h = script::ScriptHost::create(std::move(o));
        if (!h) return std::move(h).error();
        s->host_ = std::move(*h);
        s->host_->set_current_scene(rel);
        script::add_script_systems(s->sim_, *s->host_);
        s->sim_.input = &s->input_;
        if (sessions) ++*sessions;
        return std::unique_ptr<TestSession>(std::move(s));
    };
}

// The game under test: a Player that rises while Space is held and a counter script.
void write_game(const TempProject& p) {
    script::register_components();
    p.write("assets/scripts/player.luau", R"lua(
local P = {}
P.speed = 2
function P:update(dt)
    if input.down("Space") then
        local q = self.entity.position
        self.entity.position = vector.create(q.x, q.y + self.speed * dt, q.z)
    end
end
return P
)lua");
    scene::Scene s;
    const auto player = s.create("Player");
    s.world().add<script::ScriptComponent>(player).script = "scripts/player.luau";
    s.create("Ground");
    REQUIRE(s.save_file(p.root / "scenes/main.vscene").ok());
    scene::Scene level;
    level.create("Exit");
    REQUIRE(level.save_file(p.root / "scenes/level.vscene").ok());
}

const TestCaseResult* find(const TestRunSummary& s, std::string_view name) {
    for (const auto& r : s.results)
        if (r.name == name) return &r;
    return nullptr;
}

} // namespace

TEST_CASE("tests: discovery finds Luau test files and captures under tests/ in path order") {
    TempProject p;
    p.write("tests/b.test.luau", "return {}");
    p.write("tests/a/one.test.luau", "return {}");
    p.write("tests/run.vcapture", "{}");
    p.write("tests/helper.luau", "return {}");     // not a test file
    p.write("tests/.hidden/x.test.luau", "return {}"); // hidden folders are skipped
    p.write("assets/scripts/c.test.luau", "return {}"); // outside tests/
    const auto files = discover_tests(p.root);
    REQUIRE(files.size() == 3);
    CHECK(files[0].path == "tests/a/one.test.luau");
    CHECK(files[1].path == "tests/b.test.luau");
    CHECK(files[2].path == "tests/run.vcapture");
    CHECK(files[0].kind == TestFileKind::Script);
    CHECK(files[2].kind == TestFileKind::Capture);
    CHECK(discover_tests(p.root / "nowhere").empty());
}

TEST_CASE("tests: error locations are split from Luau messages") {
    auto l = parse_error_location("tests/player.test.luau:12: expected 3, got 4");
    REQUIRE(l);
    CHECK(l->file == "tests/player.test.luau");
    CHECK(l->line == 12);
    CHECK(l->message == "expected 3, got 4");
    l = parse_error_location("scripts/enemy.luau:update: scripts/enemy.luau:7: attempt to index nil");
    REQUIRE(l);
    CHECK(l->file == "scripts/enemy.luau");
    CHECK(l->line == 7);
    CHECK_FALSE(parse_error_location("timed out after 600 frames"));
    CHECK_FALSE(parse_error_location("frame 12: Player: position"));
}

TEST_CASE("tests: Luau cases pass, fail at their line, skip, wait and press controls") {
    TempProject p;
    write_game(p);
    p.write("tests/player.test.luau", R"lua(local T = {}

function T:test_player_exists(t)
    t:expect(scene.find("Player") ~= nil, "the scene has a Player")
    t:equal({ 1, 2, x = "a" }, { 1, 2, x = "a" })
    t:near(0.1 + 0.2, 0.3)
    t:near(vector.create(1, 2, 3), vector.create(1, 2, 3.00001), 1e-3)
end

function T:test_space_lifts_the_player(t)
    local player = scene.find("Player")
    local y = player.position.y
    t:hold("Space")
    t:wait(30)
    t:release("Space")
    t:log("rose to", player.position.y)
    t:near(player.position.y - y, 1.0, 0.05, "two units a second for half a second")
    local after = player.position.y
    t:wait(10)
    t:equal(player.position.y, after, "released")
    t:press("Space", 3)
    t:wait_until(function() return player.position.y > after end, 5, "a press moves it")
end

function T:test_counts_wrong(t)
    t:wait(2)
    t:equal(2 + 2, 5, "arithmetic")
end

function T:test_not_ready(t)
    t:skip("needs the boss level")
end

function T:test_runtime_error(t)
    local missing = nil
    return missing.field
end

function T:test_never_finishes(t)
    t:wait_until(function() return false end, 1000)
end

return T
)lua");
    p.write("tests/setup.test.luau", R"lua(
local T = {}
T.timeout = 20
function T:setup(t)
    self.made = scene.spawn("Made by setup")
end
function T:test_setup_ran(t)
    t:expect(scene.find("Made by setup") ~= nil)
    t:expect(self.made ~= nil)
end
function T:test_each_case_gets_a_fresh_scene(t)
    t:equal(#scene.query("Script") >= 1, true)
    t:expect(scene.find("Leftover") == nil, "the previous case's entity is gone")
    scene.spawn("Leftover")
end
function T:test_waits_seconds(t)
    t:wait_seconds(0.1)
    t:expect(t.time >= 0.1 - 1e-6, "time advanced")
    t:expect(t.frame >= 6)
end
function T:test_scene_transition_continues(t)
    t:expect(scene.load("scenes/level.vscene"))
    t:wait(2)
    t:expect(scene.find("Exit") ~= nil, "the level loaded")
    t:expect(scene.current() == "scenes/level.vscene")
end
function T:test_slow(t)
    t:wait(100)
end
return T
)lua");
    p.write("tests/broken.test.luau", "local T = {\nreturn T\n");
    p.write("tests/empty.test.luau", "return { helper = function() end }");

    int sessions = 0;
    std::vector<std::string> started;
    TestObserver obs;
    obs.on_case_start = [&](const TestFile& f, const std::string& n) { started.push_back(f.path + "::" + n); };
    auto run = run_tests(p.root, {}, mini_factory(p.root, &sessions), obs);
    REQUIRE(run);
    const auto& s = *run;

    const auto* exists = find(s, "test_player_exists");
    REQUIRE(exists);
    CHECK_MESSAGE(exists->status == TestStatus::Passed, exists->message);

    const auto* lift = find(s, "test_space_lifts_the_player");
    REQUIRE(lift);
    CHECK_MESSAGE(lift->status == TestStatus::Passed, lift->message);
    REQUIRE(lift->logs.size() == 1);
    CHECK(lift->logs[0].starts_with("rose to "));

    const auto* wrong = find(s, "test_counts_wrong");
    REQUIRE(wrong);
    CHECK(wrong->status == TestStatus::Failed);
    CHECK(wrong->message == "arithmetic: expected 5, got 4");
    CHECK(wrong->location == "tests/player.test.luau");
    CHECK(wrong->line == 27);
    CHECK(wrong->frames >= 3);

    const auto* skip = find(s, "test_not_ready");
    REQUIRE(skip);
    CHECK(skip->status == TestStatus::Skipped);
    CHECK(skip->message == "needs the boss level");

    const auto* rt = find(s, "test_runtime_error");
    REQUIRE(rt);
    CHECK(rt->status == TestStatus::Failed);
    CHECK(rt->line == 36);

    const auto* never = find(s, "test_never_finishes");
    REQUIRE(never);
    CHECK(never->status == TestStatus::Failed);
    CHECK(never->message.find("timed out after 600 frames") != std::string::npos);

    for (const char* n : {"test_setup_ran", "test_each_case_gets_a_fresh_scene", "test_waits_seconds", "test_scene_transition_continues"}) {
        const auto* r = find(s, n);
        REQUIRE_MESSAGE(r, n);
        CHECK_MESSAGE(r->status == TestStatus::Passed, n, ": ", r->message);
    }
    const auto* slow = find(s, "test_slow");
    REQUIRE(slow);
    CHECK(slow->status == TestStatus::Failed); // T.timeout = 20
    CHECK(slow->message.find("timed out after 20 frames") != std::string::npos);

    // Files in path order, cases in source order; broken and empty files are errors.
    REQUIRE(started.size() >= 6);
    CHECK(started[0] == "tests/player.test.luau::test_player_exists");
    CHECK(started[1] == "tests/player.test.luau::test_space_lifts_the_player");
    const auto* broken = find(s, "(load)");
    REQUIRE(broken);
    CHECK(broken->file == "tests/broken.test.luau");
    CHECK(broken->status == TestStatus::Error);
    CHECK(broken->line == 2); // Luau reports the unexpected `return`
    CHECK(s.errors == 2); // broken + empty
    CHECK(s.passed == 6);
    CHECK(s.failed == 4);
    CHECK(s.skipped == 1);
    CHECK_FALSE(s.ok());
    CHECK(sessions == 4 + 6 + 5); // one listing session per file + one per case

    SUBCASE("filter, file selection and stop on first failure") {
        TestRunOptions o;
        o.filter = "setup.test.luau::test_setup";
        auto f = run_tests(p.root, o, mini_factory(p.root));
        REQUIRE(f);
        REQUIRE(f->results.size() == 1);
        CHECK(f->ok());
        o.filter = "test_setup"; // a bare case filter hides unrelated load errors too
        f = run_tests(p.root, o, mini_factory(p.root));
        REQUIRE(f);
        CHECK(f->results.size() == 1);
        o = {};
        o.files = {"tests/player.test.luau", "tests/missing.test.luau"};
        o.stop_on_failure = true;
        f = run_tests(p.root, o, mini_factory(p.root));
        REQUIRE(f);
        CHECK(f->results.front().status == TestStatus::Error); // the missing file
        CHECK(f->results.size() == 1);
    }

    SUBCASE("JUnit XML and the JSON line format") {
        const std::string xml = junit_xml(s, "My <Game>");
        CHECK(xml.find("<testsuites name=\"My &lt;Game&gt;\"") != std::string::npos);
        CHECK(xml.find("<testsuite name=\"tests/player.test.luau\" tests=\"6\" failures=\"3\" errors=\"0\" skipped=\"1\"") != std::string::npos);
        CHECK(xml.find("<failure message=\"arithmetic: expected 5, got 4\"/>") != std::string::npos);
        CHECK(xml.find("<skipped message=\"needs the boss level\"/>") != std::string::npos);
        CHECK(xml.find("file=\"tests/player.test.luau\" line=\"27\"") != std::string::npos);
        CHECK(xml.find("<system-out>rose to ") != std::string::npos);
        for (const auto& r : s.results) {
            auto line = json::stringify(to_json(r), false);
            CHECK(line.find('\n') == std::string::npos);
            auto back = test_result_from_json(*json::parse(line));
            REQUIRE(back);
            CHECK(back->file == r.file);
            CHECK(back->name == r.name);
            CHECK(back->status == r.status);
            CHECK(back->message == r.message);
            CHECK(back->line == r.line);
            CHECK(back->logs == r.logs);
        }
        CHECK_FALSE(test_result_from_json(json::Value(3)));
    }
}

TEST_CASE("tests: cases drive analog axes, the mouse, the wheel and typed text and set their frame rate (ADR-1056)") {
    TempProject p;
    write_game(p);
    p.write("tests/pointer.test.luau", R"lua(local T = {}
T.fps = 30

function T:test_analog_and_pointer(t)
    t:axis("Pad.LeftX", 0.35)
    t:mouse_to(100, 50)
    t:scroll(2)
    t:type("hé")
    t:wait(1)
    t:near(input.gamepad_axis("LeftX"), 0.35, 1e-4, "analog stick")
    t:equal(input.mouse_position(), vector.create(100, 50, 0), "mouse_to")
    t:equal(input.mouse_delta(), vector.create(100, 50, 0), "first move")
    t:equal(input.mouse_wheel(), 2, "wheel")
    t:equal(input.text(), "hé", "typed")
    t:mouse_by(5, -5)
    t:wait(1)
    t:equal(input.mouse_position(), vector.create(105, 45, 0), "mouse_by")
    t:equal(input.mouse_delta(), vector.create(5, -5, 0), "relative move")
    t:equal(input.mouse_wheel(), 0, "the wheel lasts one frame")
    t:equal(input.text(), "", "text lasts one frame")
    t:compose("ni hao", 2)
    t:wait(1)
    local reading, cursor = input.composition()
    t:equal(reading, "ni hao", "composition")
    t:equal(cursor, 2, "composition cursor")
    t:wait(1)
    t:equal((input.composition()), "ni hao", "a composition lasts until it changes")
    t:compose("")
    t:type("你好")
    t:wait(1)
    t:equal((input.composition()), "", "committed")
    t:equal(input.text(), "你好", "the converted text is typed")
    t:near(input.gamepad_axis("LeftX"), 0.35, 1e-4, "an axis stays")
    t:release("Pad.LeftX")
    t:wait(1)
    t:equal(input.gamepad_axis("LeftX"), 0, "released")
end

function T:test_frame_rate(t)
    local t0 = t.time
    t:wait(30)
    t:near(t.time - t0, 1.0, 1e-3, "30 frames at T.fps = 30 are one second")
end

function T:test_axis_needs_an_axis(t)
    t:axis("Space", 1)
    t:wait(2)
end

return T
)lua");
    auto run = run_tests(p.root, {}, mini_factory(p.root), {});
    REQUIRE(run);
    for (const char* name : {"test_analog_and_pointer", "test_frame_rate"}) {
        const auto* r = find(*run, name);
        REQUIRE(r);
        CHECK_MESSAGE(r->status == TestStatus::Passed, name, ": ", r->message);
    }
    const auto* bad = find(*run, "test_axis_needs_an_axis");
    REQUIRE(bad);
    CHECK(bad->status == TestStatus::Failed);
    CHECK(bad->message.find("not a gamepad axis") != std::string::npos);
    // Without T.fps the run's step applies.
    p.write("tests/pointer.test.luau", R"lua(local T = {}
function T:test_default_rate(t)
    local t0 = t.time
    t:wait(30)
    t:near(t.time - t0, 0.25, 1e-3, "30 frames at 120 fps")
end
return T
)lua");
    TestRunOptions o;
    o.frame_seconds = 1.0f / 120.0f;
    auto fast = run_tests(p.root, o, mini_factory(p.root), {});
    REQUIRE(fast);
    const auto* d = find(*fast, "test_default_rate");
    REQUIRE(d);
    CHECK_MESSAGE(d->status == TestStatus::Passed, d->message);
}

TEST_CASE("tests: cases drive several gamepads and touch (ADR-1649)") {
    TempProject p;
    write_game(p);
    p.write("tests/pads.test.luau", R"lua(local T = {}

function T:test_two_pads(t)
    t:hold("Pad.South")
    t:pad(1)
    t:axis("Pad.LeftX", -0.5)
    t:press("Pad.East", 2)
    t:wait(1)
    t:expect(input.gamepad_button("South", 0), "pad 0 holds South")
    t:expect(not input.gamepad_button("South", 1), "pad 1 does not")
    t:expect(input.gamepad_button("East", 1), "pad 1 presses East")
    t:expect(not input.gamepad_button("East", 0), "pad 0 does not")
    t:near(input.gamepad_axis("LeftX", 1), -0.5, 1e-4, "pad 1 stick")
    t:equal(input.gamepad_axis("LeftX", 0), 0, "pad 0 stick")
    t:expect(input.gamepad_connected(1), "pad 1 connected")
    t:expect(not input.gamepad_connected(2), "pad 2 untouched")
    t:release("Pad.South") -- on pad 1: pad 0 keeps it
    t:wait(2)
    t:expect(input.gamepad_button("South", 0), "still held on pad 0")
    t:expect(not input.gamepad_button("East", 1), "the press ended")
    t:pad(0)
    t:release("Pad.South")
    t:wait(1)
    t:expect(not input.gamepad_button("South", 0), "released on pad 0")
end

function T:test_touch(t)
    t:equal(input.touch_count(), 0, "no fingers")
    t:touch(7, 0.25, 0.5, 0.8)
    t:touch(9, 0.75, 0.1)
    t:wait(1)
    t:equal(input.touch_count(), 2, "two fingers")
    local at, id = input.touch(1)
    t:near(at, vector.create(0.25, 0.5, 0.8), 1e-4, "first finger")
    t:equal(id, 7, "first id")
    t:touch(7, 0.3, 0.6) -- a move keeps its place
    t:lift(9)
    t:wait(1)
    t:equal(input.touch_count(), 1, "one lifted")
    at, id = input.touch(1)
    t:near(at, vector.create(0.3, 0.6, 1), 1e-4, "moved")
    t:equal(id, 7, "same finger")
    t:lift(7)
    t:tap(0.5, 0.5, 2)
    t:wait(1)
    t:equal(input.touch_count(), 1, "a tap is down")
    t:wait(2)
    t:equal(input.touch_count(), 0, "and lifts by itself")
end

function T:test_bad_pad(t)
    t:pad(4)
end

function T:test_bad_touch(t)
    t:touch(1, "left", 0)
end

return T
)lua");
    auto run = run_tests(p.root, {}, mini_factory(p.root), {});
    REQUIRE(run);
    for (const char* name : {"test_two_pads", "test_touch"}) {
        const auto* r = find(*run, name);
        REQUIRE(r);
        CHECK_MESSAGE(r->status == TestStatus::Passed, name, ": ", r->message);
    }
    const auto* bad_pad = find(*run, "test_bad_pad");
    REQUIRE(bad_pad);
    CHECK(bad_pad->status != TestStatus::Passed);
    CHECK(bad_pad->message.find("gamepad index from 0 to 3") != std::string::npos);
    const auto* bad_touch = find(*run, "test_bad_touch");
    REQUIRE(bad_touch);
    CHECK(bad_touch->status != TestStatus::Passed);
    CHECK(bad_touch->message.find("x and y from 0 to 1") != std::string::npos);
}

TEST_CASE("tests: recorded sessions replay as cases and fail where the game changed") {
    TempProject p;
    write_game(p);
    // Record 90 frames holding Space for the first 30.
    {
        auto f = mini_factory(p.root)(TestSessionRequest{.seed = 7});
        REQUIRE(f);
        TestSession& s = **f;
        gameplay::Capture cap;
        cap.scene = "scenes/main.vscene";
        cap.seed = 7;
        cap.digest_interval = 30;
        gameplay::ReplayInput recorded;
        s.simulation().input = &recorded;
        for (int i = 0; i < 90; ++i) {
            s.input().set_key("Space", i < 30);
            const auto st = gameplay::sample_input(s.input());
            cap.add_frame(st, 1.0f / 60.0f);
            recorded.set(st);
            s.simulation().tick(s.scene(), 1.0f / 60.0f);
            s.input().end_frame();
            recorded.end_frame();
            cap.after_tick(s.scene());
        }
        cap.finish(s.scene());
        REQUIRE(cap.save(p.root / "tests/jump.vcapture").ok());
    }
    auto run = run_tests(p.root, {}, mini_factory(p.root));
    REQUIRE(run);
    REQUIRE(run->results.size() == 1);
    CHECK_MESSAGE(run->results[0].status == TestStatus::Passed, run->results[0].message);
    CHECK(run->results[0].name == "jump.vcapture");
    CHECK(run->results[0].frames == 90);

    // The player now rises faster: the replay diverges.
    p.write("assets/scripts/player.luau", R"lua(
local P = {}
P.speed = 3
function P:update(dt)
    if input.down("Space") then
        local q = self.entity.position
        self.entity.position = vector.create(q.x, q.y + self.speed * dt, q.z)
    end
end
return P
)lua");
    run = run_tests(p.root, {}, mini_factory(p.root));
    REQUIRE(run);
    REQUIRE(run->results.size() == 1);
    CHECK(run->results[0].status == TestStatus::Failed);
    CHECK(run->results[0].message.find("replay diverged at") != std::string::npos);
    CHECK(run->results[0].message.find("Player") != std::string::npos);
}

// Issue #30: a runtime error raised by a game script while a case runs fails the case, unless the
// case expects it (t:expect_error) or the file allows script errors.
TEST_CASE("tests: game-script errors during a case fail it unless expected") {
    TempProject p;
    script::register_components();
    p.write("assets/scripts/boom.luau", R"lua(local B = {}
function B:update(dt)
    if time.now() > 0.2 then
        error("kaboom from the game")
    end
end
return B
)lua");
    {
        scene::Scene s;
        s.world().add<script::ScriptComponent>(s.create("Boom")).script = "scripts/boom.luau";
        REQUIRE(s.save_file(p.root / "scenes/main.vscene").ok());
        scene::Scene quiet;
        quiet.create("Calm");
        REQUIRE(quiet.save_file(p.root / "scenes/quiet.vscene").ok());
    }
    p.write("tests/boom.test.luau", R"lua(local T = {}
function T:test_wait(t)
    t:wait(60)
    t:expect(true)
end
function T:test_expected(t)
    t:expect_error("kaboom")
    t:wait(60)
end
function T:test_expected_in_fn(t)
    t:expect_error("own error", function() error("my own error") end)
    t:expect_error("kaboom")
    t:wait(60)
end
function T:test_wrong_error_in_fn(t)
    t:expect_error("kaboom")
    t:expect_error("other", function() error("something else") end)
end
function T:test_expectation_keeps_its_message(t)
    t:wait(60)
    t:equal(1, 2, "own check")
end
return T
)lua");
    p.write("tests/quiet.test.luau", R"lua(local T = {}
T.scene = "scenes/quiet.vscene"
function T:test_never_raised(t)
    t:expect_error("kaboom")
    t:wait(30)
end
function T:test_clean(t)
    t:wait(30)
end
return T
)lua");
    p.write("tests/allowed.test.luau", R"lua(local T = {}
T.allow_script_errors = true
function T:test_allowed(t)
    t:wait(60)
end
return T
)lua");
    p.write("tests/setup.test.luau", R"lua(local T = {}
T.scene = "scenes/quiet.vscene"
function T:setup(t)
    error("setup broke")
end
function T:test_after_setup(t)
end
return T
)lua");
    auto run = run_tests(p.root, {}, mini_factory(p.root), {});
    REQUIRE(run);
    const auto status = [&](std::string_view n) {
        const auto* r = find(*run, n);
        REQUIRE_MESSAGE(r, n);
        return r->status;
    };
    const auto* wait = find(*run, "test_wait");
    REQUIRE(wait);
    CHECK(wait->status == TestStatus::Failed);
    CHECK_MESSAGE(wait->message.find("script error(s) during the case") != std::string::npos, wait->message);
    CHECK_MESSAGE(wait->message.find("kaboom from the game") != std::string::npos, wait->message);
    CHECK_MESSAGE(wait->location.find("boom.luau") != std::string::npos, wait->location);
    CHECK(wait->line == 4);
    CHECK(status("test_expected") == TestStatus::Passed);
    CHECK(status("test_expected_in_fn") == TestStatus::Passed);
    const auto* wrong = find(*run, "test_wrong_error_in_fn");
    REQUIRE(wrong);
    CHECK(wrong->status == TestStatus::Failed);
    CHECK(wrong->message.find("something else") != std::string::npos);
    const auto* own = find(*run, "test_expectation_keeps_its_message");
    REQUIRE(own);
    CHECK(own->status == TestStatus::Failed);
    CHECK_MESSAGE(own->message.find("own check") != std::string::npos, own->message);
    const auto* never = find(*run, "test_never_raised");
    REQUIRE(never);
    CHECK(never->status == TestStatus::Failed);
    CHECK(never->message.find("no script error containing") != std::string::npos);
    CHECK(status("test_clean") == TestStatus::Passed); // errors of earlier cases do not leak in
    CHECK(status("test_allowed") == TestStatus::Passed);
    CHECK(status("test_after_setup") == TestStatus::Failed);

    TestRunOptions lenient;
    lenient.allow_script_errors = true;
    lenient.files = {"tests/boom.test.luau"};
    auto again = run_tests(p.root, lenient, mini_factory(p.root), {});
    REQUIRE(again);
    const auto* w2 = find(*again, "test_wait");
    REQUIRE(w2);
    CHECK(w2->status == TestStatus::Passed);
}
