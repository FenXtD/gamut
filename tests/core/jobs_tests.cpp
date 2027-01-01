// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"
#include "gamut/core/jobs.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <numeric>
#include <ostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace gamut::jobs;

TEST_CASE("jobs: submit and wait on counter") {
    JobSystem js(4);
    CHECK(js.worker_count() == 4);
    std::atomic<int> sum{0};
    Counter c;
    for (int i = 1; i <= 1000; ++i) js.submit([&sum, i] { sum += i; }, &c);
    js.wait(c);
    CHECK(c.done());
    CHECK(sum == 500500);
}

TEST_CASE("jobs: parallel_for covers every index exactly once") {
    JobSystem js(3);
    std::vector<int> hits(100000, 0);
    js.parallel_for(0, hits.size(), 64, [&](std::size_t b, std::size_t e) {
        for (std::size_t i = b; i < e; ++i) hits[i] += 1;
    });
    CHECK(std::accumulate(hits.begin(), hits.end(), 0) == 100000);
    CHECK(*std::min_element(hits.begin(), hits.end()) == 1);
}

TEST_CASE("jobs: nested waits do not deadlock") {
    JobSystem js(2);
    std::atomic<int> leaf{0};
    Counter outer;
    for (int i = 0; i < 16; ++i) {
        js.submit(
            [&] {
                Counter inner;
                for (int j = 0; j < 16; ++j) js.submit([&] { ++leaf; }, &inner);
                js.wait(inner);
            },
            &outer);
    }
    js.wait(outer);
    CHECK(leaf == 256);
}

TEST_CASE("jobs: priorities all execute") {
    JobSystem js(1);
    std::atomic<int> n{0};
    Counter c;
    js.submit([&] { ++n; }, &c, Priority::Background);
    js.submit([&] { ++n; }, &c, Priority::High);
    js.submit([&] { ++n; }, &c, Priority::Normal);
    js.wait(c);
    CHECK(n == 3);
}

TEST_CASE("task graph: dependencies are respected") {
    JobSystem js(4);
    std::atomic<int> order{0};
    int a_at = -1, b_at = -1, c_at = -1, d_at = -1;
    TaskGraph g;
    const auto a = g.add("a", [&] { a_at = order++; });
    const auto b = g.add("b", [&] { b_at = order++; });
    const auto c = g.add("c", [&] { c_at = order++; });
    const auto d = g.add("d", [&] { d_at = order++; });
    g.precede(a, b);
    g.precede(a, c);
    g.precede(b, d);
    g.precede(c, d);
    for (int run = 0; run < 50; ++run) {
        order = 0;
        REQUIRE(g.run(js));
        CHECK(a_at == 0);
        CHECK(b_at > a_at);
        CHECK(c_at > a_at);
        CHECK(d_at == 3);
    }
}

TEST_CASE("task graph: cycles are rejected") {
    JobSystem js(1);
    TaskGraph g;
    const auto a = g.add("a", [] {});
    const auto b = g.add("b", [] {});
    g.precede(a, b);
    g.precede(b, a);
    CHECK(g.has_cycle());
    CHECK_FALSE(g.run(js));
}

TEST_CASE("jobs: a thread outside the pool does not run Background jobs while it waits") {
    JobSystem js(1);
    std::atomic<bool> worker_busy{false}, release{false};
    Counter blocker;
    // Occupy the only worker so the Background job below stays queued.
    js.submit(
        [&] {
            worker_busy = true;
            while (!release) std::this_thread::yield();
        },
        &blocker, Priority::High);
    while (!worker_busy) std::this_thread::yield();
    std::atomic<std::uint32_t> background_thread{~0u};
    Counter background, frame;
    js.submit([&] { background_thread = js.current_thread_index(); }, &background, Priority::Background);
    js.submit([] {}, &frame, Priority::Normal);
    js.wait(frame); // runs the Normal job itself, leaves the Background one for a worker
    CHECK(frame.done());
    CHECK_FALSE(background.done());
    release = true;
    js.wait(background);
    js.wait(blocker);
    CHECK(background_thread.load() == 1);
}

// ADR-1306: an exception from a job used to escape JobSystem::wait on the waiting thread before
// the job's decrement, so the counter never reached zero and the waiter's frame (which other jobs
// still referenced) was unwound under them. Now every job finishes first, then wait rethrows.
TEST_CASE("jobs: wait rethrows a job's exception only after every job of the counter has run") {
    JobSystem js(1);
    // Keep the only worker busy so the waiting thread runs the jobs itself.
    std::atomic<bool> release{false}, worker_busy{false};
    Counter hold;
    js.submit([&] {
        worker_busy = true;
        while (!release.load()) std::this_thread::yield();
    }, &hold, Priority::High);
    while (!worker_busy.load()) std::this_thread::yield();

    Counter c;
    std::atomic<int> ran{0};
    for (int i = 0; i < 8; ++i) js.submit([&ran] { ++ran; }, &c);
    js.submit([] { throw std::runtime_error("first"); }, &c);
    js.submit([] { throw std::runtime_error("second"); }, &c);
    for (int i = 0; i < 8; ++i) js.submit([&ran] { ++ran; }, &c);
    std::string caught;
    try {
        js.wait(c);
    } catch (const std::runtime_error& e) {
        caught = e.what();
    }
    CHECK((caught == "first" || caught == "second")); // queue order decides which ran first
    CHECK(c.done());
    CHECK(ran.load() == 16);
    // The counter is reusable and does not rethrow again.
    js.submit([&ran] { ++ran; }, &c);
    CHECK_NOTHROW(js.wait(c));
    CHECK(ran.load() == 17);
    release = true;
    js.wait(hold);
}

TEST_CASE("jobs: parallel_for and task graphs stop cleanly when a body throws (ADR-1306)") {
    JobSystem js(3);
    std::atomic<int> in_flight{0}, max_seen{0};
    bool threw = false;
    try {
        js.parallel_for(0, 4096, 1, [&](std::size_t b, std::size_t e) {
            ++in_flight;
            if (b <= 1000 && 1000 < e) {
                --in_flight;
                throw std::logic_error("chunk");
            }
            std::this_thread::sleep_for(std::chrono::microseconds(50));
            max_seen = std::max(max_seen.load(), in_flight.load());
            --in_flight;
        });
    } catch (const std::logic_error&) {
        threw = true;
    }
    CHECK(threw);
    CHECK(in_flight.load() == 0); // no helper is still inside the body after the rethrow

    TaskGraph g;
    std::atomic<int> after{0}, side{0};
    const auto a = g.add("a", [] { throw std::runtime_error("a"); });
    const auto b = g.add("b", [&] { ++after; });
    const auto s = g.add("s", [&] { ++side; });
    g.precede(a, b);
    CHECK_THROWS_AS((void)g.run(js), std::runtime_error);
    CHECK(after.load() == 0); // a successor of the failed task does not run
    CHECK(side.load() == 1);  // independent tasks still finish before the rethrow
    (void)s;
}
