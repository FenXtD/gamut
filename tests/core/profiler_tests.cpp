// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/core/profiler.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <ostream>
#include <string>
#include <filesystem>
#include <thread>

using namespace gamut;

TEST_CASE("profiler: zones are captured only while capturing, nested depth recorded") {
    { GAMUT_PROFILE_SCOPE("before"); }
    profiler::begin_capture();
    {
        GAMUT_PROFILE_SCOPE("outer");
        { GAMUT_PROFILE_SCOPE("inner"); }
    }
    std::thread t([] {
        profiler::set_thread_name("test-worker");
        GAMUT_PROFILE_SCOPE("thread");
    });
    t.join();
    const auto zones = profiler::end_capture();
    REQUIRE(zones.size() == 3);
    CHECK(std::string(zones[0].name) == "outer");
    CHECK(zones[0].depth == 0);
    CHECK(std::string(zones[1].name) == "inner");
    CHECK(zones[1].depth == 1);
    CHECK(zones[1].begin_ns >= zones[0].begin_ns);
    CHECK(zones[1].end_ns <= zones[0].end_ns);
    CHECK(zones[2].thread != zones[0].thread);

    const auto path = std::filesystem::temp_directory_path() / "gamut_trace_test.json";
    REQUIRE(profiler::write_chrome_trace(path, zones).ok());
    auto doc = json::parse(*fs::read_text(path));
    REQUIRE(doc.ok());
    CHECK((*doc)["traceEvents"].size() >= 3);
    std::filesystem::remove(path);
}

TEST_CASE("sample window: percentiles over rolling window") {
    profiler::SampleWindow w(100);
    for (int i = 1; i <= 100; ++i) w.add(i);
    CHECK(w.percentile(0) == 1);
    CHECK(w.percentile(100) == 100);
    CHECK(w.percentile(50) == doctest::Approx(50.5));
    CHECK(w.mean() == doctest::Approx(50.5));
    w.add(1000);
    CHECK(w.count() == 100);
    CHECK(w.max() == 1000);
    CHECK(w.min() == 2);
    CHECK(w.ordered().back() == 1000);
}

namespace {
void busy_ms(double ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(static_cast<long long>(ms * 1000));
    while (std::chrono::steady_clock::now() < until) {
    }
}
} // namespace

TEST_CASE("profiler: intern returns stable pointers for equal names") {
    const char* a = profiler::intern(std::string("system.") + "physics");
    const char* b = profiler::intern("system.physics");
    CHECK(a == b);
    CHECK(std::string(a) == "system.physics");
    CHECK(profiler::intern("system.other") != a);
}

TEST_CASE("profiler: frame profiler aggregates frame times and per-scope totals") {
    profiler::FrameProfiler fp(100);
    CHECK(profiler::capturing());
    fp.frame(); // first boundary: no frame yet
    CHECK(fp.frames_profiled() == 0);
    for (int i = 0; i < 6; ++i) {
        {
            GAMUT_PROFILE_SCOPE("work");
            busy_ms(2.0);
            { GAMUT_PROFILE_SCOPE("work"); } // nested same name: counted once
        }
        for (int k = 0; k < 3; ++k) {
            GAMUT_PROFILE_SCOPE("small");
        }
        fp.frame();
    }
    CHECK(fp.frames_profiled() == 6);
    const auto r = fp.report();
    CHECK(r.frames == 6);
    CHECK(r.p50_ms >= 2.0);
    CHECK(r.p95_ms >= r.p50_ms);
    CHECK(r.p99_ms >= r.p95_ms);
    CHECK(r.max_ms >= r.p99_ms);
    REQUIRE(r.scopes.size() == 2);
    CHECK(r.scopes[0].name == "work"); // sorted by time
    CHECK(r.scopes[0].mean_ms >= 2.0);
    CHECK(r.scopes[0].mean_ms < r.mean_ms + 0.5);
    CHECK(r.scopes[0].calls_per_frame == doctest::Approx(2.0));
    CHECK(r.scopes[1].name == "small");
    CHECK(r.scopes[1].calls_per_frame == doctest::Approx(3.0));

    fp.set_paused(true);
    { GAMUT_PROFILE_SCOPE("work"); }
    fp.frame();
    CHECK(fp.frames_profiled() == 6);
    fp.set_paused(false);
    fp.reset();
    CHECK(fp.report().frames == 0);
    CHECK(fp.report().scopes.empty());
}

TEST_CASE("profiler: frame profiler records the zones of the next frames for a trace") {
    profiler::FrameProfiler fp(10);
    fp.frame();
    fp.record(2);
    CHECK(fp.recording());
    CHECK(fp.take_recording().empty());
    { GAMUT_PROFILE_SCOPE("a"); }
    fp.frame();
    { GAMUT_PROFILE_SCOPE("b"); }
    fp.frame();
    { GAMUT_PROFILE_SCOPE("c"); } // after the recording window
    fp.frame();
    CHECK_FALSE(fp.recording());
    auto zones = fp.take_recording();
    REQUIRE(zones.size() == 2);
    CHECK(std::string(zones[0].name) == "a");
    CHECK(std::string(zones[1].name) == "b");
    CHECK(fp.take_recording().empty());

    fp.record(100);
    { GAMUT_PROFILE_SCOPE("d"); }
    fp.frame();
    fp.stop_recording();
    zones = fp.take_recording();
    REQUIRE(zones.size() == 1);
    CHECK(std::string(zones[0].name) == "d");
}

TEST_CASE("profiler: report json carries frame percentiles, scopes and counters") {
    profiler::FrameReport r;
    r.frames = 3;
    r.mean_ms = 16.5;
    r.p50_ms = 16.0;
    r.p95_ms = 18.0;
    r.p99_ms = 19.0;
    r.max_ms = 20.0;
    r.scopes.push_back({"pass.forward", 4.0, 5.0, 6.0, 4.0, 1.0});
    r.counters.emplace_back("gpu.texture_bytes", 1024.0);
    auto parsed = json::parse(profiler::report_json(r));
    REQUIRE(parsed);
    const auto& v = *parsed;
    CHECK(v["frames"].as_number() == 3);
    CHECK(v["frame"]["p95_ms"].as_number() == doctest::Approx(18.0));
    CHECK(v["frame"]["p99_ms"].as_number() == doctest::Approx(19.0));
    CHECK(v["scopes"][0]["name"].as_string() == "pass.forward");
    CHECK(v["scopes"][0]["mean_ms"].as_number() == doctest::Approx(4.0));
    CHECK(v["counters"]["gpu.texture_bytes"].as_number() == 1024);
}

TEST_CASE("profiler: scopes first seen late are averaged over the whole window") {
    profiler::FrameProfiler fp(50);
    fp.frame();
    for (int i = 0; i < 3; ++i) fp.frame();
    { GAMUT_PROFILE_SCOPE("late"); }
    fp.frame();
    const auto r = fp.report();
    REQUIRE(r.frames == 4);
    REQUIRE(r.scopes.size() == 1);
    CHECK(r.scopes[0].calls_per_frame == doctest::Approx(0.25));
}

TEST_CASE("profiler: GPU pass times form per-frame GPU samples and appear in the JSON report (ADR-0500)") {
    profiler::FrameProfiler fp(10);
    fp.gpu_pass("dropped", 5.0); // before the first frame boundary: no frame to attribute it to
    fp.frame();
    CHECK(fp.report().gpu_frames == 0);
    CHECK(profiler::report_json(fp.report()).find("\"gpu\"") == std::string::npos);

    fp.gpu_pass("shadow", 1.0);
    fp.gpu_pass("lighting", 2.0);
    fp.gpu_pass("lighting", 0.5); // two passes with one name are summed
    fp.frame();
    fp.frame(); // no arrivals: no GPU sample
    fp.gpu_pass("lighting", 3.0);
    fp.gpu_pass("ui", 0.25); // first seen later: zero-filled for the earlier GPU sample
    fp.frame();

    const auto r = fp.report();
    CHECK(r.frames == 3);
    CHECK(r.gpu_frames == 2);
    CHECK(r.gpu_mean_ms == doctest::Approx((3.5 + 3.25) / 2));
    CHECK(r.gpu_last_ms == doctest::Approx(3.25));
    CHECK(r.gpu_max_ms == doctest::Approx(3.5));
    REQUIRE(r.gpu_passes.size() == 3);
    CHECK(r.gpu_passes[0].name == "lighting");
    CHECK(r.gpu_passes[0].mean_ms == doctest::Approx(2.75));
    CHECK(r.gpu_passes[0].calls_per_frame == doctest::Approx(1.5));
    CHECK(r.gpu_passes[1].name == "shadow");
    CHECK(r.gpu_passes[1].mean_ms == doctest::Approx(0.5));
    CHECK(r.gpu_passes[2].name == "ui");
    CHECK(r.gpu_passes[2].mean_ms == doctest::Approx(0.125));

    auto j = json::parse(profiler::report_json(r));
    REQUIRE(j.ok());
    const auto* gpu = j.value().find("gpu");
    REQUIRE(gpu);
    CHECK(gpu->find("frames")->as_number() == 2);
    REQUIRE(gpu->find("passes")->size() == 3);

    fp.set_paused(true);
    fp.gpu_pass("lighting", 9.0);
    fp.frame(); // paused: discarded
    fp.set_paused(false);
    fp.frame();
    CHECK(fp.report().gpu_frames == 2);
    fp.reset();
    CHECK(fp.report().gpu_frames == 0);
    CHECK(fp.report().gpu_passes.empty());
}

TEST_CASE("profiler: custom counters (ADR-0602)") {
    profiler::counters_clear();
    CHECK(profiler::counter_set("enemies", 4));
    CHECK(profiler::counter_add("spawns"));
    CHECK(profiler::counter_add("spawns", 2));
    CHECK_FALSE(profiler::counter_set("bad", std::numeric_limits<double>::infinity()));
    CHECK_FALSE(profiler::counter_set("", 1));
    REQUIRE(profiler::counter_get("enemies"));
    CHECK(*profiler::counter_get("enemies") == 4);
    CHECK(*profiler::counter_get("spawns") == 3);
    CHECK_FALSE(profiler::counter_get("missing"));
    CHECK(profiler::counter_set("kind", 1)); // the last write decides the kind
    CHECK(profiler::counter_add("kind", 1));
    CHECK(profiler::counters_snapshot().size() == 3);
    profiler::counter_remove("kind");

    profiler::FrameProfiler fp;
    fp.frame(); // the first frame only starts timing; per-frame counters still reset
    CHECK(*profiler::counter_get("spawns") == 0);
    profiler::counter_add("spawns", 3);
    fp.frame();
    CHECK(*profiler::counter_get("spawns") == 0); // per-frame counters reset each frame
    CHECK(*profiler::counter_get("enemies") == 4);
    profiler::counter_set("enemies", 8);
    profiler::counter_add("spawns", 5);
    fp.frame();

    const auto r = fp.report();
    REQUIRE(r.custom.size() == 2);
    CHECK(r.custom[0].name == "enemies");
    CHECK(r.custom[0].kind == profiler::CounterKind::Value);
    CHECK(r.custom[0].mean == doctest::Approx(6));
    CHECK(r.custom[0].min == doctest::Approx(4));
    CHECK(r.custom[0].max == doctest::Approx(8));
    CHECK(r.custom[0].last == doctest::Approx(8));
    CHECK(r.custom[1].name == "spawns");
    CHECK(r.custom[1].kind == profiler::CounterKind::PerFrame);
    CHECK(r.custom[1].mean == doctest::Approx(4));
    CHECK(r.custom[1].last == doctest::Approx(5));
    CHECK(profiler::report_json(r).find("custom_counters") != std::string::npos);

    profiler::counter_remove("enemies");
    fp.frame();
    CHECK(fp.report().custom.size() == 1);

    profiler::counters_clear();
    for (std::size_t i = 0; i < profiler::kMaxCounters; ++i) CHECK(profiler::counter_set("c" + std::to_string(i), 1));
    CHECK_FALSE(profiler::counter_set("one too many", 1));
    CHECK(profiler::counter_set("c0", 2)); // existing names still update
    profiler::counters_clear();
    CHECK(profiler::counters_snapshot().empty());
}

TEST_CASE("frame reports round-trip through JSON (ADR-0964)") {
    profiler::FrameReport r;
    r.frames = 300;
    r.mean_ms = 12.5;
    r.p50_ms = 12.0;
    r.p99_ms = 20.0;
    r.last_ms = 11.0;
    r.scopes.push_back({.name = "render", .mean_ms = 5.0, .p95_ms = 6.0, .max_ms = 9.0, .last_ms = 4.5, .calls_per_frame = 1.0});
    r.gpu_frames = 290;
    r.gpu_p95_ms = 7.0;
    r.gpu_passes.push_back({.name = "shadows", .mean_ms = 1.5});
    profiler::CounterStats c;
    c.name = "enemies";
    c.kind = profiler::CounterKind::PerFrame;
    c.last = 3;
    c.max = 9;
    r.custom.push_back(c);
    r.counters.emplace_back("frame.triangles", 123456.0);
    const auto back = profiler::report_from_value(*json::parse(profiler::report_json(r)));
    CHECK(back.frames == 300);
    CHECK(back.p99_ms == doctest::Approx(20.0));
    CHECK(back.last_ms == doctest::Approx(11.0));
    REQUIRE(back.scopes.size() == 1);
    CHECK(back.scopes[0].last_ms == doctest::Approx(4.5));
    CHECK(back.gpu_frames == 290);
    CHECK(back.gpu_p95_ms == doctest::Approx(7.0));
    REQUIRE(back.gpu_passes.size() == 1);
    CHECK(back.gpu_passes[0].name == "shadows");
    REQUIRE(back.custom.size() == 1);
    CHECK(back.custom[0].kind == profiler::CounterKind::PerFrame);
    CHECK(back.custom[0].max == doctest::Approx(9.0));
    REQUIRE(back.counters.size() == 1);
    CHECK(back.counters[0].first == "frame.triangles");
}

TEST_CASE("profiler: report frame counts from a remote JSON saturate instead of overflowing (ADR-1414)") {
    // profile_link feeds remote JSON here; 1e300 used to be an undefined double-to-size_t cast.
    const auto huge = profiler::report_from_value(*json::parse(R"({"frames": 1e300, "gpu": {"frames": 1e300}})"));
    CHECK(huge.frames == static_cast<std::size_t>(INT64_MAX));
    CHECK(huge.gpu_frames == static_cast<std::size_t>(INT64_MAX));
    const auto neg = profiler::report_from_value(*json::parse(R"({"frames": -7, "gpu": {"frames": "x"}})"));
    CHECK(neg.frames == 0);
    CHECK(neg.gpu_frames == 0);
    CHECK(profiler::report_from_value(*json::parse(R"({"frames": 12.9})")).frames == 12);
}
