// SPDX-License-Identifier: Apache-2.0
#include "gamut/core/jobs.hpp"
#include "gamut/core/log.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

namespace gamut::jobs {

namespace {
// ADR-0902: web builds without pthreads (no SharedArrayBuffer, so no cross-origin isolation is
// needed to host them) have no worker threads; every job runs on the submitting thread.
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
constexpr bool kInlineJobs = true;
#else
constexpr bool kInlineJobs = false;
#endif
thread_local const JobSystem* t_owner = nullptr;
thread_local std::uint32_t t_index = 0;
} // namespace

JobSystem::JobSystem(std::uint32_t worker_count) {
    if constexpr (kInlineJobs) {
        local_.push_back(std::make_unique<Queue>());
        return;
    }
    if (worker_count == 0) {
        const unsigned hw = std::thread::hardware_concurrency();
        worker_count = hw > 1 ? hw - 1 : 1;
    }
    local_.reserve(worker_count + 1);
    for (std::uint32_t i = 0; i <= worker_count; ++i) local_.push_back(std::make_unique<Queue>());
    workers_.reserve(worker_count);
    for (std::uint32_t i = 1; i <= worker_count; ++i) workers_.emplace_back([this, i] { worker_main(i); });
}

JobSystem::~JobSystem() {
    {
        std::lock_guard lock(sleep_mutex_);
        running_.store(false, std::memory_order_release);
    }
    sleep_cv_.notify_all();
    for (auto& t : workers_) t.join();
    // Drain anything submitted but never executed so counters are released.
    while (try_run_one(0)) {
    }
}

std::uint32_t JobSystem::current_thread_index() const noexcept { return t_owner == this ? t_index : 0; }

void JobSystem::submit(JobFn fn, Counter* counter, Priority priority) {
    if (counter) counter->value_.fetch_add(1, std::memory_order_acq_rel);
    if constexpr (kInlineJobs) {
        Job job{std::move(fn), counter};
        execute(job);
        return;
    }
    Queue* q = nullptr;
    if (priority == Priority::High) q = &high_;
    else if (priority == Priority::Background) q = &background_;
    else q = local_[current_thread_index()].get();
    {
        std::lock_guard lock(q->mutex);
        q->jobs.push_back({std::move(fn), counter});
        q->size.store(q->jobs.size(), std::memory_order_release);
    }
    // seq_cst pairs with the sleeper's seq_cst increment of sleepers_ (Dekker): either the
    // sleeper sees queued_ > 0 in its wait predicate, or we see it counted and wake it. Busy
    // pools never touch the sleep mutex or issue a futex wake per job.
    queued_.fetch_add(1, std::memory_order_seq_cst);
    if (sleepers_.load(std::memory_order_seq_cst) > 0) {
        {
            std::lock_guard lock(sleep_mutex_);
        }
        sleep_cv_.notify_one();
    }
}

bool JobSystem::pop_local(std::uint32_t self, Job& out) {
    Queue& q = *local_[self];
    if (q.size.load(std::memory_order_acquire) == 0) return false;
    std::lock_guard lock(q.mutex);
    if (q.jobs.empty()) return false;
    out = std::move(q.jobs.back());
    q.jobs.pop_back();
    q.size.store(q.jobs.size(), std::memory_order_release);
    return true;
}

bool JobSystem::steal(std::uint32_t self, Job& out) {
    const std::size_t n = local_.size();
    for (std::size_t k = 1; k <= n; ++k) {
        const std::size_t victim = (self + k) % n;
        if (victim == self) continue;
        Queue& q = *local_[victim];
        if (q.size.load(std::memory_order_acquire) == 0) continue;
        std::unique_lock lock(q.mutex, std::try_to_lock);
        if (!lock.owns_lock() || q.jobs.empty()) continue;
        out = std::move(q.jobs.front());
        q.jobs.pop_front();
        q.size.store(q.jobs.size(), std::memory_order_release);
        stolen_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool JobSystem::try_run_one(std::uint32_t self, bool allow_background) {
    Job job;
    auto take_from = [&](Queue& q) {
        if (q.size.load(std::memory_order_acquire) == 0) return false;
        std::lock_guard lock(q.mutex);
        if (q.jobs.empty()) return false;
        job = std::move(q.jobs.front());
        q.jobs.pop_front();
        q.size.store(q.jobs.size(), std::memory_order_release);
        return true;
    };
    if (take_from(high_) || pop_local(self, job) || steal(self, job) || (allow_background && take_from(background_))) {
        queued_.fetch_sub(1, std::memory_order_acq_rel);
        execute(job);
        return true;
    }
    return false;
}

void JobSystem::execute(Job& job) {
    try {
        job.fn();
    } catch (...) {
        // Unwinding out of here would skip the decrement (wait() never returns) or, on the
        // waiting thread, leave the waiter's frame while other jobs still use it (ADR-1306).
        if (!job.counter) {
            GAMUT_LOG_ERROR("jobs", "a job without a counter threw; nothing can receive the exception");
            std::terminate();
        }
        job.counter->capture(std::current_exception());
    }
    executed_.fetch_add(1, std::memory_order_relaxed);
    if (job.counter) job.counter->value_.fetch_sub(1, std::memory_order_acq_rel);
}

void JobSystem::worker_main(std::uint32_t index) {
    t_owner = this;
    t_index = index;
    while (running_.load(std::memory_order_acquire)) {
        if (try_run_one(index)) continue;
        std::unique_lock lock(sleep_mutex_);
        sleepers_.fetch_add(1, std::memory_order_seq_cst);
        sleep_cv_.wait(lock, [&] {
            return !running_.load(std::memory_order_acquire) || queued_.load(std::memory_order_seq_cst) > 0;
        });
        sleepers_.fetch_sub(1, std::memory_order_relaxed);
    }
}

void JobSystem::wait(Counter& counter) {
    const std::uint32_t self = current_thread_index();
    std::uint32_t idle_spins = 0;
    std::chrono::steady_clock::time_point idle_since{};
    // External threads (the game/render thread) help only with frame work: picking up a
    // Background job (an asset decode, a mesh-shape build) here would stall the frame for its
    // whole duration. Workers keep running them; there is always at least one worker.
    const bool allow_background = self != 0;
    while (!counter.done()) {
        if (try_run_one(self, allow_background)) {
            idle_spins = 0;
            continue;
        }
        // Remaining work is running on other threads; back off progressively. Yield for up to
        // half a millisecond before sleeping: Windows rounds even a 50 us sleep up to its timer
        // period (1 to 15.6 ms), which made short parallel_for calls slower than serial ones.
        if (++idle_spins < 64) {
            std::this_thread::yield();
            continue;
        }
        const auto now = std::chrono::steady_clock::now();
        if (idle_spins == 64) idle_since = now;
        if (now - idle_since < std::chrono::microseconds(500)) std::this_thread::yield();
        else std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    if (counter.failed_.load(std::memory_order_acquire)) {
        std::exception_ptr e = std::move(counter.error_);
        counter.error_ = nullptr;
        counter.failed_.store(false, std::memory_order_release); // the counter can be reused
        std::rethrow_exception(e);
    }
}

void JobSystem::parallel_for(std::size_t begin, std::size_t end, std::size_t grain,
                             const std::function<void(std::size_t, std::size_t)>& body) {
    if (end <= begin) return;
    grain = std::max<std::size_t>(grain, 1);
    const std::size_t count = end - begin;
    const std::size_t threads = static_cast<std::size_t>(worker_count()) + 1;
    // Several chunks per thread so uneven rows balance, but never below the caller's grain.
    const std::size_t max_chunks = threads * 4;
    const std::size_t chunk = std::max(grain, (count + max_chunks - 1) / max_chunks);
    if (count <= chunk) {
        body(begin, end);
        return;
    }
    const std::size_t chunks = (count + chunk - 1) / chunk;
    // One shared cursor instead of one job per chunk: at most worker_count() helper jobs are
    // queued and every participant claims chunks with a single fetch_add (the batch-claiming
    // scheme of Unity's IJobParallelFor and Intel TBB's auto partitioner). The caller works too.
    struct Range {
        std::atomic<std::size_t> next;
        std::size_t end;
        std::size_t chunk;
        const std::function<void(std::size_t, std::size_t)>* body;
    } range{{begin}, end, chunk, &body};
    const auto drain = [](Range& r) {
        for (;;) {
            const std::size_t s = r.next.fetch_add(r.chunk, std::memory_order_relaxed);
            if (s >= r.end) return;
            try {
                (*r.body)(s, std::min(r.end, s + r.chunk));
            } catch (...) {
                r.next.store(r.end, std::memory_order_relaxed); // stop handing out chunks
                throw;
            }
        }
    };
    Counter counter;
    const std::size_t helpers = std::min<std::size_t>(worker_count(), chunks - 1);
    for (std::size_t h = 0; h < helpers; ++h) submit([&range, &drain] { drain(range); }, &counter, Priority::High);
    // The caller's share must not unwind past the helpers still reading `range` (ADR-1306).
    try {
        drain(range);
    } catch (...) {
        counter.capture(std::current_exception());
    }
    wait(counter);
}

JobSystemStats JobSystem::stats() const noexcept {
    return {executed_.load(std::memory_order_relaxed), stolen_.load(std::memory_order_relaxed), worker_count()};
}

TaskGraph::TaskId TaskGraph::add(std::string name, JobFn fn, Priority priority) {
    tasks_.push_back({std::move(name), std::move(fn), priority, {}, 0});
    return static_cast<TaskId>(tasks_.size() - 1);
}

void TaskGraph::precede(TaskId before, TaskId after) {
    tasks_[before].successors.push_back(after);
    ++tasks_[after].predecessor_count;
}

bool TaskGraph::has_cycle() const {
    std::vector<std::uint32_t> indeg(tasks_.size());
    for (std::size_t i = 0; i < tasks_.size(); ++i) indeg[i] = tasks_[i].predecessor_count;
    std::vector<TaskId> ready;
    for (TaskId i = 0; i < tasks_.size(); ++i)
        if (indeg[i] == 0) ready.push_back(i);
    std::size_t visited = 0;
    while (!ready.empty()) {
        const TaskId t = ready.back();
        ready.pop_back();
        ++visited;
        for (const TaskId s : tasks_[t].successors)
            if (--indeg[s] == 0) ready.push_back(s);
    }
    return visited != tasks_.size();
}

bool TaskGraph::run(JobSystem& jobs) {
    if (tasks_.empty()) return true;
    if (has_cycle()) return false;
    auto remaining = std::make_unique<std::atomic<std::uint32_t>[]>(tasks_.size());
    for (std::size_t i = 0; i < tasks_.size(); ++i) remaining[i].store(tasks_[i].predecessor_count);
    Counter counter;
    std::function<void(TaskId)> launch;
    launch = [&](TaskId id) {
        jobs.submit(
            [&, id] {
                tasks_[id].fn();
                for (const TaskId s : tasks_[id].successors)
                    if (remaining[s].fetch_sub(1, std::memory_order_acq_rel) == 1) launch(s);
            },
            &counter, tasks_[id].priority);
    };
    for (TaskId i = 0; i < tasks_.size(); ++i)
        if (tasks_[i].predecessor_count == 0) launch(i);
    jobs.wait(counter);
    return true;
}

} // namespace gamut::jobs
