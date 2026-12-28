// SPDX-License-Identifier: Apache-2.0
#include "gamut/core/profiler.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <mutex>
#include <numeric>
#include <unordered_set>

namespace gamut::profiler {

namespace {
struct ThreadBuffer {
    std::mutex mutex;
    std::vector<Zone> zones;
    std::uint32_t id{0};
    std::string name;
    std::uint16_t depth{0};
    std::uint64_t generation{0};
};

std::atomic<bool> g_capturing{false};
std::atomic<std::uint64_t> g_generation{0};
std::atomic<std::uint32_t> g_next_thread{1};
std::mutex g_registry_mutex;
std::vector<std::shared_ptr<ThreadBuffer>>& registry() {
    static std::vector<std::shared_ptr<ThreadBuffer>> r;
    return r;
}
std::vector<std::pair<std::uint32_t, std::string>> g_thread_names;

double percentile_sorted(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    p = std::clamp(p, 0.0, 100.0);
    // Nearest-rank with linear interpolation between neighbours.
    const double rank = p / 100.0 * static_cast<double>(sorted.size() - 1);
    const auto lo = static_cast<std::size_t>(rank);
    const std::size_t hi = std::min(lo + 1, sorted.size() - 1);
    const double t = rank - static_cast<double>(lo);
    return sorted[lo] + (sorted[hi] - sorted[lo]) * t;
}

ThreadBuffer& local_buffer() {
    thread_local std::shared_ptr<ThreadBuffer> buffer = [] {
        auto b = std::make_shared<ThreadBuffer>();
        b->id = g_next_thread.fetch_add(1);
        std::lock_guard lock(g_registry_mutex);
        registry().push_back(b);
        return b;
    }();
    return *buffer;
}
constexpr std::size_t kMaxZonesPerThread = 1u << 20;
} // namespace

void begin_capture() {
    std::lock_guard lock(g_registry_mutex);
    for (auto& b : registry()) {
        std::lock_guard bl(b->mutex);
        b->zones.clear();
    }
    g_generation.fetch_add(1);
    g_capturing.store(true, std::memory_order_release);
}

std::vector<Zone> end_capture() {
    g_capturing.store(false, std::memory_order_release);
    std::vector<Zone> all;
    std::lock_guard lock(g_registry_mutex);
    for (auto& b : registry()) {
        std::lock_guard bl(b->mutex);
        all.insert(all.end(), b->zones.begin(), b->zones.end());
        b->zones.clear();
    }
    // Coarse clocks (100 ns on Windows) give nested zones equal begin times: parents first.
    std::stable_sort(all.begin(), all.end(), [](const Zone& a, const Zone& b) {
        if (a.begin_ns != b.begin_ns) return a.begin_ns < b.begin_ns;
        if (a.thread != b.thread) return a.thread < b.thread;
        return a.depth < b.depth;
    });
    return all;
}

std::vector<Zone> drain() {
    std::vector<Zone> all;
    std::lock_guard lock(g_registry_mutex);
    for (auto& b : registry()) {
        std::lock_guard bl(b->mutex);
        all.insert(all.end(), b->zones.begin(), b->zones.end());
        b->zones.clear();
    }
    std::stable_sort(all.begin(), all.end(), [](const Zone& a, const Zone& b) {
        if (a.begin_ns != b.begin_ns) return a.begin_ns < b.begin_ns;
        if (a.thread != b.thread) return a.thread < b.thread;
        return a.depth < b.depth;
    });
    return all;
}

const char* intern(std::string_view name) {
    static std::mutex m;
    static std::unordered_set<std::string> names; // node-based: element addresses are stable
    std::lock_guard lock(m);
    return names.emplace(name).first->c_str();
}

bool capturing() noexcept { return g_capturing.load(std::memory_order_relaxed); }

void set_thread_name(const char* name) {
    ThreadBuffer& b = local_buffer();
    b.name = name;
    std::lock_guard lock(g_registry_mutex);
    g_thread_names.emplace_back(b.id, name);
}

ScopedZone::ScopedZone(const char* name) noexcept : name_(name), begin_(0), active_(capturing()) {
    if (active_) {
        ++local_buffer().depth;
        begin_ = now_ns();
    }
}

ScopedZone::~ScopedZone() {
    if (!active_) return;
    const std::uint64_t end = now_ns();
    ThreadBuffer& b = local_buffer();
    --b.depth;
    if (!capturing()) return;
    std::lock_guard lock(b.mutex);
    if (b.zones.size() < kMaxZonesPerThread) b.zones.push_back({name_, begin_, end, b.id, b.depth});
}

Status write_chrome_trace(const std::filesystem::path& path, const std::vector<Zone>& zones) {
    json::Value events = json::Value::array();
    const std::uint64_t origin = zones.empty() ? 0 : zones.front().begin_ns;
    {
        std::lock_guard lock(g_registry_mutex);
        for (const auto& [id, name] : g_thread_names) {
            json::Value meta = json::Value::object();
            meta.set("name", "thread_name");
            meta.set("ph", "M");
            meta.set("pid", 1);
            meta.set("tid", id);
            json::Value args = json::Value::object();
            args.set("name", name);
            meta.set("args", std::move(args));
            events.push(std::move(meta));
        }
    }
    for (const Zone& z : zones) {
        json::Value e = json::Value::object();
        e.set("name", z.name);
        e.set("ph", "X");
        e.set("pid", 1);
        e.set("tid", z.thread);
        e.set("ts", static_cast<double>(z.begin_ns - origin) / 1000.0);
        e.set("dur", static_cast<double>(z.end_ns - z.begin_ns) / 1000.0);
        events.push(std::move(e));
    }
    json::Value root = json::Value::object();
    root.set("traceEvents", std::move(events));
    root.set("displayTimeUnit", "ms");
    return fs::write_text_atomic(path, json::stringify(root, false));
}

void SampleWindow::add(double value) {
    last_ = value;
    if (capacity_ == 0) return;
    if (samples_.size() < capacity_) {
        samples_.push_back(value);
    } else {
        samples_[head_] = value;
        head_ = (head_ + 1) % capacity_;
    }
}

double SampleWindow::percentile(double p) const {
    if (samples_.empty()) return 0.0;
    std::vector<double> sorted = samples_;
    std::sort(sorted.begin(), sorted.end());
    return percentile_sorted(sorted, p);
}

double SampleWindow::mean() const {
    if (samples_.empty()) return 0.0;
    return std::accumulate(samples_.begin(), samples_.end(), 0.0) / static_cast<double>(samples_.size());
}
double SampleWindow::min() const { return samples_.empty() ? 0.0 : *std::min_element(samples_.begin(), samples_.end()); }
double SampleWindow::max() const { return samples_.empty() ? 0.0 : *std::max_element(samples_.begin(), samples_.end()); }

std::vector<double> SampleWindow::ordered() const {
    std::vector<double> out;
    out.reserve(samples_.size());
    if (samples_.size() < capacity_) return samples_;
    for (std::size_t i = 0; i < samples_.size(); ++i) out.push_back(samples_[(head_ + i) % samples_.size()]);
    return out;
}

// ---- FrameProfiler --------------------------------------------------------------------------------

namespace {
struct CounterTable {
    std::mutex mutex;
    std::map<std::string, CounterValue, std::less<>> values;
};
CounterTable& counter_table() {
    static CounterTable t;
    return t;
}
bool counter_write(std::string_view name, double v, CounterKind kind) {
    if (name.empty() || name.size() > 128 || !std::isfinite(v)) return false;
    auto& t = counter_table();
    std::lock_guard lock(t.mutex);
    auto it = t.values.find(name);
    if (it == t.values.end()) {
        if (t.values.size() >= kMaxCounters) return false;
        it = t.values.emplace(std::string(name), CounterValue{std::string(name), 0.0, kind}).first;
    }
    it->second.kind = kind;
    if (kind == CounterKind::Value) it->second.value = v;
    else it->second.value += v;
    return true;
}
} // namespace

bool counter_set(std::string_view name, double value) { return counter_write(name, value, CounterKind::Value); }
bool counter_add(std::string_view name, double delta) { return counter_write(name, delta, CounterKind::PerFrame); }

std::optional<double> counter_get(std::string_view name) {
    auto& t = counter_table();
    std::lock_guard lock(t.mutex);
    const auto it = t.values.find(name);
    if (it == t.values.end()) return std::nullopt;
    return it->second.value;
}

void counter_remove(std::string_view name) {
    auto& t = counter_table();
    std::lock_guard lock(t.mutex);
    if (const auto it = t.values.find(name); it != t.values.end()) t.values.erase(it);
}

void counters_clear() {
    auto& t = counter_table();
    std::lock_guard lock(t.mutex);
    t.values.clear();
}

std::vector<CounterValue> counters_snapshot() {
    auto& t = counter_table();
    std::lock_guard lock(t.mutex);
    std::vector<CounterValue> out;
    out.reserve(t.values.size());
    for (const auto& [name, v] : t.values) out.push_back(v);
    return out;
}

void counters_end_frame() {
    auto& t = counter_table();
    std::lock_guard lock(t.mutex);
    for (auto& [name, v] : t.values)
        if (v.kind == CounterKind::PerFrame) v.value = 0;
}

FrameProfiler::FrameProfiler(std::size_t window_frames)
    : window_(std::max<std::size_t>(window_frames, 1)), frame_ms_(window_), gpu_total_(window_) {
    if (!capturing()) begin_capture();
}

FrameProfiler::~FrameProfiler() {
    if (capturing()) (void)end_capture();
}

void FrameProfiler::reset() {
    frame_ms_.clear();
    scopes_.clear();
    gpu_scopes_.clear();
    gpu_pending_.clear();
    gpu_total_.clear();
    custom_.clear();
    frames_ = 0;
    last_ns_ = 0;
}

void FrameProfiler::frame() {
    if (!capturing()) begin_capture(); // someone ended the capture (e.g. a one-off trace)
    const std::uint64_t now = now_ns();
    std::vector<Zone> zones = drain();
    const bool have_frame = last_ns_ != 0;
    const double frame_ms = have_frame ? static_cast<double>(now - last_ns_) / 1e6 : 0.0;
    last_ns_ = now;
    if (record_left_ > 0) {
        recorded_.insert(recorded_.end(), zones.begin(), zones.end());
        if (--record_left_ == 0) record_done_ = true;
    }
    if (paused_ || !have_frame) {
        gpu_pending_.clear();
        counters_end_frame();
        return;
    }
    {
        // Custom counters: one sample per frame; names that went away leave the report.
        const std::vector<CounterValue> now_values = counters_snapshot();
        counters_end_frame();
        for (auto it = custom_.begin(); it != custom_.end();) {
            const bool live = std::any_of(now_values.begin(), now_values.end(), [&](const CounterValue& c) { return c.name == it->first; });
            it = live ? std::next(it) : custom_.erase(it);
        }
        for (const CounterValue& c : now_values) {
            auto it = custom_.find(c.name);
            if (it == custom_.end()) it = custom_.emplace(c.name, std::pair{SampleWindow(window_), c.kind}).first;
            it->second.second = c.kind;
            it->second.first.add(c.value);
        }
    }
    if (!gpu_pending_.empty()) {
        double total = 0;
        for (const auto& [name, v] : gpu_pending_) {
            total += v.first;
            if (gpu_scopes_.find(name) != gpu_scopes_.end()) continue;
            Scope sc{SampleWindow(window_), SampleWindow(window_)};
            for (std::size_t i = 0; i < gpu_total_.count(); ++i) {
                sc.ms.add(0.0);
                sc.calls.add(0.0);
            }
            gpu_scopes_.emplace(name, std::move(sc));
        }
        for (auto& [name, sc] : gpu_scopes_) {
            const auto it = gpu_pending_.find(name);
            sc.ms.add(it == gpu_pending_.end() ? 0.0 : it->second.first);
            sc.calls.add(it == gpu_pending_.end() ? 0.0 : it->second.second);
        }
        gpu_total_.add(total);
        gpu_pending_.clear();
    }
    frame_ms_.add(frame_ms);
    ++frames_;
    // Per name: total time with nested same-name zones counted once (per thread, outermost).
    struct Acc {
        double ms{0};
        double calls{0};
    };
    // Keep drain()'s chronological order; aggregation only needs each thread/name stream ordered.
    // Sorting by thread again here would repeat work already done by drain().
    std::map<std::string_view, Acc> acc;
    std::map<std::pair<std::uint32_t, std::string_view>, std::uint64_t> open_until; // thread+name -> end of outermost
    for (const Zone& z : zones) {
        const std::string_view name(z.name ? z.name : "?");
        Acc& a = acc[name];
        a.calls += 1;
        auto& until = open_until[{z.thread, name}];
        if (z.begin_ns >= until) {
            a.ms += static_cast<double>(z.end_ns - z.begin_ns) / 1e6;
            until = z.end_ns;
        }
    }
    for (const auto& [name, a] : acc) {
        auto it = scopes_.find(name);
        if (it != scopes_.end()) continue;
        // A scope first seen now gets zero samples for the earlier frames of the window, so every
        // scope is averaged over the same frames.
        Scope sc{SampleWindow(window_), SampleWindow(window_)};
        for (std::size_t i = 1; i < frame_ms_.count(); ++i) {
            sc.ms.add(0.0);
            sc.calls.add(0.0);
        }
        scopes_.emplace(std::string(name), std::move(sc));
    }
    for (auto& [name, sc] : scopes_) {
        const auto it = acc.find(name);
        sc.ms.add(it == acc.end() ? 0.0 : it->second.ms);
        sc.calls.add(it == acc.end() ? 0.0 : it->second.calls);
    }
}

void FrameProfiler::gpu_pass(std::string_view name, double ms) {
    auto it = gpu_pending_.find(name);
    if (it == gpu_pending_.end()) it = gpu_pending_.emplace(std::string(name), std::pair<double, double>{0.0, 0.0}).first;
    it->second.first += ms;
    it->second.second += 1;
}

FrameReport FrameProfiler::report() const {
    FrameReport r;
    r.frames = frame_ms_.count();
    r.mean_ms = frame_ms_.mean();
    std::vector<double> sorted_frame_times = frame_ms_.ordered();
    std::sort(sorted_frame_times.begin(), sorted_frame_times.end());
    r.p50_ms = percentile_sorted(sorted_frame_times, 50);
    r.p95_ms = percentile_sorted(sorted_frame_times, 95);
    r.p99_ms = percentile_sorted(sorted_frame_times, 99);
    r.max_ms = frame_ms_.max();
    r.last_ms = frame_ms_.last();
    for (const auto& [name, sc] : scopes_)
        r.scopes.push_back({name, sc.ms.mean(), sc.ms.percentile(95), sc.ms.max(), sc.ms.last(), sc.calls.mean()});
    std::stable_sort(r.scopes.begin(), r.scopes.end(), [](const ScopeStats& a, const ScopeStats& b) { return a.mean_ms > b.mean_ms; });
    for (const auto& [name, w] : custom_)
        r.custom.push_back({name, w.second, w.first.mean(), w.first.min(), w.first.max(), w.first.last()});
    r.gpu_frames = gpu_total_.count();
    if (r.gpu_frames > 0) {
        r.gpu_mean_ms = gpu_total_.mean();
        r.gpu_p95_ms = gpu_total_.percentile(95);
        r.gpu_max_ms = gpu_total_.max();
        r.gpu_last_ms = gpu_total_.last();
        for (const auto& [name, sc] : gpu_scopes_)
            r.gpu_passes.push_back({name, sc.ms.mean(), sc.ms.percentile(95), sc.ms.max(), sc.ms.last(), sc.calls.mean()});
        std::stable_sort(r.gpu_passes.begin(), r.gpu_passes.end(),
                         [](const ScopeStats& a, const ScopeStats& b) { return a.mean_ms > b.mean_ms; });
    }
    return r;
}

void FrameProfiler::record(std::size_t frames) {
    recorded_.clear();
    record_done_ = false;
    record_left_ = frames;
}

std::vector<Zone> FrameProfiler::take_recording() {
    if (!record_done_) return {};
    record_done_ = false;
    return std::move(recorded_);
}

std::string report_json(const FrameReport& report) { return json::stringify(report_value(report), true) + "\n"; }

FrameReport report_from_value(const json::Value& v) {
    FrameReport r;
    const auto num = [](const json::Value* o, std::string_view key) {
        const json::Value* f = o ? o->find(key) : nullptr;
        return f ? f->as_number() : 0.0;
    };
    // Frame counts saturate (as_int) rather than casting a hostile 1e300 or inf (ADR-1414).
    const auto count = [](const json::Value* o, std::string_view key) {
        const json::Value* f = o ? o->find(key) : nullptr;
        return f ? static_cast<std::size_t>(std::max<std::int64_t>(0, f->as_int())) : std::size_t{0};
    };
    const auto scopes = [&](const json::Value* arr, std::vector<ScopeStats>& out) {
        if (!arr || !arr->is_array()) return;
        for (const json::Value& e : arr->as_array()) {
            ScopeStats s;
            if (const json::Value* n = e.find("name")) s.name = n->as_string_or("");
            s.mean_ms = num(&e, "mean_ms");
            s.p95_ms = num(&e, "p95_ms");
            s.max_ms = num(&e, "max_ms");
            s.last_ms = num(&e, "last_ms");
            s.calls_per_frame = num(&e, "calls_per_frame");
            out.push_back(std::move(s));
        }
    };
    r.frames = count(&v, "frames");
    const json::Value* frame = v.find("frame");
    r.mean_ms = num(frame, "mean_ms");
    r.p50_ms = num(frame, "p50_ms");
    r.p95_ms = num(frame, "p95_ms");
    r.p99_ms = num(frame, "p99_ms");
    r.max_ms = num(frame, "max_ms");
    r.last_ms = num(frame, "last_ms");
    scopes(v.find("scopes"), r.scopes);
    if (const json::Value* gpu = v.find("gpu")) {
        r.gpu_frames = count(gpu, "frames");
        r.gpu_mean_ms = num(gpu, "mean_ms");
        r.gpu_p95_ms = num(gpu, "p95_ms");
        r.gpu_max_ms = num(gpu, "max_ms");
        r.gpu_last_ms = num(gpu, "last_ms");
        scopes(gpu->find("passes"), r.gpu_passes);
    }
    if (const json::Value* custom = v.find("custom_counters"); custom && custom->is_array())
        for (const json::Value& e : custom->as_array()) {
            CounterStats c;
            if (const json::Value* n = e.find("name")) c.name = n->as_string_or("");
            if (const json::Value* k = e.find("kind")) c.kind = k->as_string_or("") == "per_frame" ? CounterKind::PerFrame : CounterKind::Value;
            c.mean = num(&e, "mean");
            c.min = num(&e, "min");
            c.max = num(&e, "max");
            c.last = num(&e, "last");
            r.custom.push_back(std::move(c));
        }
    if (const json::Value* counters = v.find("counters"); counters && counters->is_object())
        for (const auto& [name, value] : counters->as_object()) r.counters.emplace_back(name, value.as_number());
    return r;
}

json::Value report_value(const FrameReport& report) {
    json::Value root = json::Value::object();
    root.set("frames", static_cast<double>(report.frames));
    json::Value frame = json::Value::object();
    frame.set("mean_ms", report.mean_ms);
    frame.set("p50_ms", report.p50_ms);
    frame.set("p95_ms", report.p95_ms);
    frame.set("p99_ms", report.p99_ms);
    frame.set("max_ms", report.max_ms);
    frame.set("last_ms", report.last_ms);
    root.set("frame", std::move(frame));
    json::Value scopes = json::Value::array();
    for (const auto& s : report.scopes) {
        json::Value v = json::Value::object();
        v.set("name", s.name);
        v.set("mean_ms", s.mean_ms);
        v.set("p95_ms", s.p95_ms);
        v.set("max_ms", s.max_ms);
        v.set("last_ms", s.last_ms);
        v.set("calls_per_frame", s.calls_per_frame);
        scopes.push(std::move(v));
    }
    root.set("scopes", std::move(scopes));
    if (report.gpu_frames > 0) {
        json::Value gpu = json::Value::object();
        gpu.set("frames", static_cast<double>(report.gpu_frames));
        gpu.set("mean_ms", report.gpu_mean_ms);
        gpu.set("p95_ms", report.gpu_p95_ms);
        gpu.set("max_ms", report.gpu_max_ms);
        gpu.set("last_ms", report.gpu_last_ms);
        json::Value passes = json::Value::array();
        for (const auto& s : report.gpu_passes) {
            json::Value v = json::Value::object();
            v.set("name", s.name);
            v.set("mean_ms", s.mean_ms);
            v.set("p95_ms", s.p95_ms);
            v.set("max_ms", s.max_ms);
            v.set("last_ms", s.last_ms);
            v.set("calls_per_frame", s.calls_per_frame);
            passes.push(std::move(v));
        }
        gpu.set("passes", std::move(passes));
        root.set("gpu", std::move(gpu));
    }
    if (!report.custom.empty()) {
        json::Value custom = json::Value::array();
        for (const auto& c : report.custom) {
            json::Value v = json::Value::object();
            v.set("name", c.name);
            v.set("kind", c.kind == CounterKind::PerFrame ? "per_frame" : "value");
            v.set("mean", c.mean);
            v.set("min", c.min);
            v.set("max", c.max);
            v.set("last", c.last);
            custom.push(std::move(v));
        }
        root.set("custom_counters", std::move(custom));
    }
    if (!report.counters.empty()) {
        json::Value counters = json::Value::object();
        for (const auto& [name, value] : report.counters) counters.set(name, value);
        root.set("counters", std::move(counters));
    }
    return root;
}

} // namespace gamut::profiler
