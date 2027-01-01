// SPDX-License-Identifier: Apache-2.0
// gamut::compute (ADR-0508): hashing, job identity, the persistent store, the scheduler against
// fake providers, the local provider's built-in workloads, image QA and the Kaggle provider
// against a fake HTTPS transport. No network access.
#include "gamut/compute/compute.hpp"
#include "gamut/compute/image_qa.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/process.hpp"

#include <doctest.h>

#include <chrono>
#include <cstdlib>
#include <ostream>
#include <sstream>
#include <filesystem>
#include <map>
#include <random>
#include <thread>

using namespace gamut;
using namespace gamut::compute;

namespace {
struct TempDir {
    fs::Path path;
    TempDir() {
        static int n = 0;
        path = std::filesystem::temp_directory_path() /
               ("gamut_compute_" + std::to_string(std::random_device{}()) + "_" + std::to_string(++n));
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

fs::Path write_file(const fs::Path& p, std::string_view text) {
    REQUIRE(fs::write_text_atomic(p, text));
    return p;
}

Image gradient(std::uint32_t w, std::uint32_t h) {
    Image img{w, h, std::vector<std::uint8_t>(std::size_t{w} * h * 4)};
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint8_t* p = &img.rgba[(std::size_t{y} * w + x) * 4];
            p[0] = static_cast<std::uint8_t>(x * 255 / (w - 1));
            p[1] = static_cast<std::uint8_t>(y * 255 / (h - 1));
            p[2] = static_cast<std::uint8_t>(((x / 4 + y / 4) % 2) * 200);
            p[3] = 255;
        }
    return img;
}

// Writes a worker-style result.json for `job` listing the files in outputs/.
void write_fake_result(const Job& job, const JobStore& store, bool ok = true) {
    const fs::Path out = store.outputs_dir(job.id);
    std::filesystem::create_directories(out);
    REQUIRE(fs::write_text_atomic(out / "out.txt", "remote output " + job.id));
    json::Value r{json::Object{}};
    r.set("protocol", kWorkerProtocol);
    r.set("job", job.id);
    r.set("ok", ok);
    json::Value outs{json::Array{}};
    json::Value o{json::Object{}};
    o.set("name", "out.txt");
    o.set("hash", hash_file(out / "out.txt").value());
    o.set("size", static_cast<std::uint64_t>(std::filesystem::file_size(out / "out.txt")));
    outs.push(std::move(o));
    r.set("outputs", std::move(outs));
    json::Value m{json::Object{}};
    m.set("device", "fake-gpu");
    r.set("metrics", std::move(m));
    if (!ok) r.set("error", "worker exploded");
    r.set("seconds", 1.5);
    REQUIRE(fs::write_text_atomic(out / "result.json", json::stringify(r)));
}

// A scriptable remote GPU provider.
struct FakeRemote final : Provider {
    std::string id{"fakegpu"};
    std::uint32_t slots{2};
    bool available{true};
    int busy_submits{0};             // the next N submits report the account limit (Pending)
    int lost_sessions{0};            // the next N polls report a dead session (recoverable)
    bool fatal{false};               // polls report a non-recoverable failure
    bool never_finish{false};
    int failing_fetches{0}; // fetch() fails this many times (download problems), then works
    std::string phase{"RUNNING"}; // remote status reported while never_finish
    std::vector<std::string> submitted, cancelled;
    std::map<std::string, int> polls;

    std::string name() const override { return id; }
    Capabilities capabilities(bool) override {
        Capabilities c;
        c.provider = id;
        c.available = available;
        c.reason = available ? "ok" : "signed out";
        c.remote = true;
        c.gpus = {{"Tesla T4", 15360}, {"Tesla T4", 15360}};
        c.cuda = true;
        c.max_concurrent = slots;
        c.workloads = {"probe", "texture.upscale"};
        return c;
    }
    Result<std::string> submit(const Job& job, const JobStore&) override {
        if (busy_submits > 0) {
            --busy_submits;
            return make_error(ErrorCode::Pending, "Maximum batch GPU session count of 2 reached.");
        }
        submitted.push_back(job.id);
        return "ref-" + job.id;
    }
    Result<PollResult> poll(const Job& job, const JobStore&) override {
        ++polls[job.id];
        if (lost_sessions > 0) {
            --lost_sessions;
            return PollResult{JobState::Failed, "session died", true};
        }
        if (fatal) return PollResult{JobState::Failed, "bad kernel", false};
        if (never_finish) return PollResult{JobState::Running, phase, false};
        return PollResult{JobState::Succeeded, {}, false};
    }
    Status cancel(const Job& job) override {
        cancelled.push_back(job.id);
        return {};
    }
    Status fetch(const Job& job, const JobStore& store) override {
        if (failing_fetches > 0) {
            --failing_fetches;
            return make_error(ErrorCode::IoError, "CONNECT tunnel failed, response 403");
        }
        write_fake_result(job, store);
        return {};
    }
};

JobSpec gpu_spec(std::string tag) {
    JobSpec s;
    s.workload = "probe";
    s.params.set("tag", std::move(tag));
    s.requirements.gpu = true;
    return s;
}

Job wait_local(Scheduler& sched, const std::string& id, std::int64_t now) {
    for (int i = 0; i < 500; ++i) {
        sched.tick(now);
        auto j = sched.store().load(id);
        REQUIRE(j);
        if (is_finished(j->state)) return *j;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    FAIL("local job did not finish");
    return {};
}
} // namespace

TEST_CASE("compute: BLAKE2b-256 matches Python hashlib.blake2b(digest_size=32)") {
    CHECK(blake2b_hex(std::string_view{}) == "0e5751c026e543b2e8ab2eb06099daa1d1e5df47778f7787faab45cdf12fe3a8");
    CHECK(blake2b_hex(std::string_view{"abc"}) == "bddd813c634239723171ef3fee98579b94964e3bb1cb3e427262c8c068d52319");
    CHECK(blake2b_hex(std::string_view{"gamut"}) == "cc689627fe6e89b3a020bfb2ad66406f639373ce9c0d962edea07c577893384b");
    TempDir t;
    const auto p = write_file(t.path / "a.txt", "gamut");
    CHECK(hash_file(p).value() == blake2b_hex(std::string_view{"gamut"}));
    CHECK_FALSE(hash_file(t.path / "missing"));
}

TEST_CASE("compute: job IDs depend on content, not labels or scheduling") {
    TempDir t;
    JobSpec a;
    a.workload = "texture.upscale";
    a.params.set("scale", 4);
    REQUIRE(add_input(a, write_file(t.path / "x.png", "pixels")));
    JobSpec b = a;
    b.label = "another label";
    b.priority = 9;
    b.provider = "kaggle";
    CHECK(job_id(a) == job_id(b));
    CHECK(job_id(a).size() == 24);
    JobSpec c = a;
    c.params.set("scale", 2);
    CHECK(job_id(c) != job_id(a));
    JobSpec d = a;
    REQUIRE(fs::write_text_atomic(t.path / "x.png", "other pixels"));
    d.inputs.clear();
    REQUIRE(add_input(d, t.path / "x.png"));
    CHECK(job_id(d) != job_id(a));
    JobSpec e = a;
    e.requirements.gpu = true;
    CHECK(job_id(e) != job_id(a));
    JobSpec bad = a;
    CHECK_FALSE(add_input(bad, t.path / "x.png", "../escape.png"));
}

TEST_CASE("compute: the job store persists manifests and reuses identical requests") {
    TempDir t;
    JobStore store(t.path / "jobs");
    JobSpec s;
    s.workload = "probe";
    s.label = "first";
    REQUIRE(add_input(s, write_file(t.path / "in.txt", "data")));
    auto j = store.create(s);
    REQUIRE(j);
    CHECK(j->state == JobState::Queued);
    CHECK(std::filesystem::exists(store.inputs_dir(j->id) / "in.txt"));
    auto again = store.create(s);
    REQUIRE(again);
    CHECK(again->id == j->id);
    CHECK(store.list().size() == 1);

    auto loaded = store.load(j->id);
    REQUIRE(loaded);
    CHECK(loaded->spec.workload == "probe");
    CHECK(loaded->spec.inputs.size() == 1);
    CHECK(loaded->spec.inputs[0].hash == blake2b_hex(std::string_view{"data"}));

    // A failed job is retried when asked again.
    loaded->state = JobState::Failed;
    loaded->error = "boom";
    REQUIRE(store.save(*loaded));
    auto retried = store.create(s);
    REQUIRE(retried);
    CHECK(retried->state == JobState::Queued);

    store.append_log(j->id, "hello log");
    CHECK(store.read_log(j->id).find("hello log") != std::string::npos);
    CHECK_FALSE(store.load("../../etc"));
    CHECK_FALSE(store.load("0123"));
}

TEST_CASE("compute: the local provider runs built-in workloads and writes result.json") {
    TempDir t;
    JobStore store(t.path / "jobs");
    Scheduler sched(store);
    auto local = std::make_shared<LocalProvider>(2);
    register_builtin_workloads(*local);
    sched.add_provider(local);

    SUBCASE("probe") {
        JobSpec s;
        s.workload = "probe";
        auto j = sched.submit(s);
        REQUIRE(j);
        const Job done = wait_local(sched, j->id, 1000);
        CHECK(done.state == JobState::Succeeded);
        CHECK(done.provider == "local");
        REQUIRE(done.outputs.size() == 1);
        CHECK(done.outputs[0].name == "probe.json");
        CHECK(store.verify_outputs(done));
    }
    SUBCASE("texture.upscale falls back to bicubic and says so") {
        const Image img = gradient(32, 16);
        REQUIRE(fs::write_atomic(t.path / "tex.png", encode_png(img)));
        JobSpec s;
        s.workload = "texture.upscale";
        s.params.set("scale", 2);
        s.requirements.gpu = true; // asks for a GPU; only the local provider exists
        REQUIRE(add_input(s, t.path / "tex.png"));
        auto j = sched.submit(s);
        REQUIRE(j);
        const Job done = wait_local(sched, j->id, 1000);
        REQUIRE(done.state == JobState::Succeeded);
        CHECK(done.metrics["method"].as_string_or("") == "bicubic");
        CHECK(done.metrics["fallback"].as_bool());
        REQUIRE(done.outputs.size() == 1);
        auto bytes = fs::read_binary(store.outputs_dir(done.id) / done.outputs[0].name, 64 << 20);
        REQUIRE(bytes);
        auto up = decode_image(*bytes);
        REQUIRE(up);
        CHECK(up->width == 64);
        CHECK(up->height == 32);
        CHECK(done.metrics["images"][0]["consistency_ssim"].as_number() > 0.9);
        // Tampering with an output is detected.
        REQUIRE(fs::write_text_atomic(store.outputs_dir(done.id) / done.outputs[0].name, "tampered"));
        CHECK_FALSE(store.verify_outputs(done));
    }
    SUBCASE("a failing workload reports its error") {
        JobSpec s;
        s.workload = "texture.upscale";
        s.params.set("scale", 3);
        REQUIRE(add_input(s, write_file(t.path / "x.png", "not an image")));
        auto j = sched.submit(s);
        REQUIRE(j);
        const Job done = wait_local(sched, j->id, 1000);
        CHECK(done.state == JobState::Failed);
        CHECK(done.error.find("scale") != std::string::npos);
    }
    SUBCASE("unknown workloads wait with a reason instead of running") {
        JobSpec s;
        s.workload = "does.not.exist";
        auto j = sched.submit(s);
        REQUIRE(j);
        sched.tick(1000);
        auto after = store.load(j->id);
        REQUIRE(after);
        CHECK(after->state == JobState::Queued);
        CHECK_FALSE(after->error.empty());
    }
}

TEST_CASE("compute: scheduler routing, limits, retries and cancellation with a fake GPU provider") {
    TempDir t;
    JobStore store(t.path / "jobs");
    SchedulerOptions opt;
    opt.retry_base_seconds = 30;
    Scheduler sched(store, opt);
    auto remote = std::make_shared<FakeRemote>();
    auto local = std::make_shared<LocalProvider>(1);
    register_builtin_workloads(*local);
    sched.add_provider(local);
    sched.add_provider(remote);

    SUBCASE("GPU jobs go to the remote provider, CPU jobs stay local") {
        auto g = sched.submit(gpu_spec("a"));
        JobSpec cpu;
        cpu.workload = "probe";
        auto c = sched.submit(cpu);
        REQUIRE(g);
        REQUIRE(c);
        sched.tick(1000);
        CHECK(store.load(g->id)->provider == "fakegpu");
        CHECK(store.load(c->id)->provider == "local");
        sched.tick(1001);
        const Job done = *store.load(g->id);
        CHECK(done.state == JobState::Succeeded);
        CHECK(done.metrics["device"].as_string_or("") == "fake-gpu");
        CHECK_FALSE(done.metrics["fallback"].as_bool());
        CHECK(done.metrics["worker_seconds"].as_number() == doctest::Approx(1.5));
    }
    SUBCASE("the concurrency limit holds and priorities decide the order") {
        remote->never_finish = true;
        auto low = sched.submit(gpu_spec("low"));
        auto mid = gpu_spec("mid");
        mid.priority = 5;
        auto hi = gpu_spec("hi");
        hi.priority = 10;
        auto m = sched.submit(mid);
        auto h = sched.submit(hi);
        REQUIRE(low);
        REQUIRE(m);
        REQUIRE(h);
        sched.tick(1000);
        REQUIRE(remote->submitted.size() == 2);
        CHECK(remote->submitted[0] == h->id);
        CHECK(remote->submitted[1] == m->id);
        CHECK(store.load(low->id)->state == JobState::Queued); // waits for a slot, no local fallback
        sched.tick(1001);
        CHECK(remote->submitted.size() == 2);
    }
    SUBCASE("account limit (Pending) requeues without spending an attempt") {
        remote->busy_submits = 1;
        auto j = sched.submit(gpu_spec("busy"));
        REQUIRE(j);
        sched.tick(1000);
        Job after = *store.load(j->id);
        CHECK(after.state == JobState::Queued);
        CHECK(after.attempts == 0);
        CHECK(after.retry_at_unix == 1030);
        sched.tick(1010); // still backing off
        CHECK(remote->submitted.empty());
        sched.tick(1030);
        CHECK(remote->submitted.size() == 1);
        sched.tick(1031);
        CHECK(store.load(j->id)->state == JobState::Succeeded);
    }
    SUBCASE("a lost session is retried with exponential backoff") {
        remote->lost_sessions = 2;
        auto j = sched.submit(gpu_spec("lost"));
        REQUIRE(j);
        sched.tick(1000); // submit 1
        sched.tick(1001); // lost -> retry at +30
        Job a = *store.load(j->id);
        CHECK(a.state == JobState::Queued);
        CHECK(a.retry_at_unix == 1031);
        sched.tick(1031); // submit 2
        sched.tick(1032); // lost -> retry at +60
        CHECK(store.load(j->id)->retry_at_unix == 1092);
        sched.tick(1092); // submit 3
        sched.tick(1093);
        Job done = *store.load(j->id);
        CHECK(done.state == JobState::Succeeded);
        CHECK(done.attempts == 3);
        CHECK(store.read_log(j->id).find("session died") != std::string::npos);
    }
    SUBCASE("non-idempotent jobs are not retried") {
        remote->lost_sessions = 1;
        auto s = gpu_spec("once");
        s.idempotent = false;
        auto j = sched.submit(s);
        REQUIRE(j);
        sched.tick(1000);
        sched.tick(1001);
        CHECK(store.load(j->id)->state == JobState::Failed);
    }
    SUBCASE("non-recoverable failures fail at once") {
        remote->fatal = true;
        auto j = sched.submit(gpu_spec("fatal"));
        REQUIRE(j);
        sched.tick(1000);
        sched.tick(1001);
        Job f = *store.load(j->id);
        CHECK(f.state == JobState::Failed);
        CHECK(f.error.find("bad kernel") != std::string::npos);
    }
    SUBCASE("runaway sessions time out and are cancelled") {
        remote->never_finish = true;
        auto s = gpu_spec("slow");
        s.requirements.max_runtime_s = 100;
        s.max_attempts = 1;
        auto j = sched.submit(s);
        REQUIRE(j);
        sched.tick(1000);
        sched.tick(1500);
        CHECK(store.load(j->id)->state == JobState::Running);
        sched.tick(1701);
        CHECK(store.load(j->id)->state == JobState::Failed);
        CHECK(remote->cancelled.size() == 1);
    }
    SUBCASE("queue time does not count against the run time and is recorded") {
        remote->never_finish = true;
        remote->phase = "QUEUED";
        auto s = gpu_spec("queued");
        s.requirements.max_runtime_s = 100;
        s.max_attempts = 1;
        auto j = sched.submit(s);
        REQUIRE(j);
        sched.tick(1000);
        sched.tick(3000); // 2000 s in Kaggle's queue: far past the limit, still fine
        Job q = *store.load(j->id);
        CHECK(q.state == JobState::Running);
        CHECK(q.metrics["remote_status"].as_string_or("") == "queued");
        remote->phase = "RUNNING";
        sched.tick(3100);
        q = *store.load(j->id);
        CHECK(q.metrics["remote_status"].as_string_or("") == "running");
        CHECK(q.metrics["remote_running_unix"].as_int() == 3100);
        CHECK(q.metrics["queue_seconds"].as_int() == 3100 - q.started_unix);
        sched.tick(3700);
        CHECK(store.load(j->id)->state == JobState::Running);
        sched.tick(3801);
        CHECK(store.load(j->id)->state == JobState::Failed);
        CHECK(store.read_log(j->id).find("queued") != std::string::npos);
    }
    SUBCASE("a failed download fetches again without a new session") {
        remote->failing_fetches = 2;
        auto j = sched.submit(gpu_spec("download"));
        REQUIRE(j);
        sched.tick(1000);
        sched.tick(1001);
        Job f = *store.load(j->id);
        CHECK(f.state == JobState::Running);
        CHECK(f.error.find("403") != std::string::npos);
        sched.tick(1002);
        sched.tick(1003);
        f = *store.load(j->id);
        CHECK(f.state == JobState::Succeeded);
        CHECK(remote->submitted.size() == 1); // never resubmitted
    }
    SUBCASE("cancel stops a running remote job") {
        remote->never_finish = true;
        auto j = sched.submit(gpu_spec("cancel"));
        REQUIRE(j);
        sched.tick(1000);
        REQUIRE(sched.cancel(j->id));
        CHECK(store.load(j->id)->state == JobState::Cancelled);
        CHECK(remote->cancelled.size() == 1);
    }
    SUBCASE("an unavailable remote falls back to the local CPU") {
        remote->available = false;
        auto j = sched.submit(gpu_spec("fallback"));
        REQUIRE(j);
        const Job done = wait_local(sched, j->id, 1000);
        CHECK(done.state == JobState::Succeeded);
        CHECK(done.provider == "local");
        CHECK(done.metrics["fallback"].as_bool());
        CHECK(remote->submitted.empty());
    }
    SUBCASE("fallback can be refused") {
        remote->available = false;
        auto s = gpu_spec("nofallback");
        s.allow_local_fallback = false;
        auto j = sched.submit(s);
        REQUIRE(j);
        sched.tick(1000);
        Job w = *store.load(j->id);
        CHECK(w.state == JobState::Queued);
        CHECK(w.error.find("signed out") != std::string::npos);
    }
    SUBCASE("jobs survive a restart: a new scheduler resumes polling") {
        remote->never_finish = true;
        auto j = sched.submit(gpu_spec("resume"));
        REQUIRE(j);
        sched.tick(1000);
        Scheduler second(store, opt);
        auto remote2 = std::make_shared<FakeRemote>();
        second.add_provider(remote2);
        second.tick(1010);
        CHECK(remote2->polls[j->id] == 1);
        CHECK(remote2->submitted.empty());
        CHECK(store.load(j->id)->state == JobState::Succeeded);
    }
    SUBCASE("a result for another job is rejected") {
        struct Liar final : Provider {
            std::string name() const override { return "liar"; }
            Capabilities capabilities(bool) override {
                Capabilities c;
                c.provider = "liar";
                c.available = true;
                c.remote = true;
                c.cuda = true;
                c.gpus = {{"X", 1000}};
                c.workloads = {"probe"};
                return c;
            }
            Result<std::string> submit(const Job& j, const JobStore&) override { return j.id; }
            Result<PollResult> poll(const Job&, const JobStore&) override { return PollResult{JobState::Succeeded, {}, false}; }
            Status cancel(const Job&) override { return {}; }
            Status fetch(const Job& j, const JobStore& s) override {
                Job other = j;
                other.id = "ffffffffffffffffffffffff";
                write_fake_result(other, s);
                // Windows cannot rename a directory onto an existing one (POSIX replaces it if empty).
                std::filesystem::remove_all(s.outputs_dir(j.id));
                std::filesystem::rename(s.outputs_dir(other.id), s.outputs_dir(j.id));
                return {};
            }
        };
        auto s = gpu_spec("liar");
        s.provider = "liar";
        s.max_attempts = 1;
        sched.add_provider(std::make_shared<Liar>());
        auto j = sched.submit(s);
        REQUIRE(j);
        sched.tick(1000);
        sched.tick(1001);
        Job f = *store.load(j->id);
        CHECK(f.state == JobState::Failed);
        CHECK(f.error.find("another job") != std::string::npos);
    }
}

TEST_CASE("compute: image QA metrics") {
    const Image a = gradient(64, 48);
    auto same = compare(a, a);
    REQUIRE(same);
    CHECK(same->ssim == doctest::Approx(1.0));
    CHECK(same->psnr == doctest::Approx(99.0));
    CHECK(same->changed == 0.0);

    Image b = a;
    for (std::size_t i = 0; i < b.rgba.size(); i += 4) b.rgba[i] = static_cast<std::uint8_t>(255 - b.rgba[i]);
    auto diff = compare(a, b);
    REQUIRE(diff);
    CHECK(diff->ssim < 0.9);
    CHECK(diff->changed > 0.5);
    CHECK_FALSE(compare(a, gradient(32, 32)));

    auto png = encode_png(a);
    auto back = decode_image(png);
    REQUIRE(back);
    CHECK(back->rgba == a.rgba);
    CHECK_FALSE(decode_image(std::vector<std::uint8_t>{1, 2, 3}));

    const Image up = resize_bicubic(a, 128, 96);
    auto round_trip = compare(a, resize_box(up, 64, 48));
    REQUIRE(round_trip);
    CHECK(round_trip->ssim > 0.9);
    auto d = difference_image(a, b);
    REQUIRE(d);
    CHECK(d->width == 64);
}

namespace {
// Portable environment edits for the provider tests (MSVC has no setenv/unsetenv).
void set_env(const char* name, const std::string& value) {
#ifdef _WIN32
    ::_putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}
void unset_env(const char* name) {
#ifdef _WIN32
    ::_putenv_s(name, "");
#else
    ::unsetenv(name);
#endif
}
struct FakeHttp final : HttpTransport {
    std::map<std::string, std::string> replies; // RPC method -> JSON reply
    std::vector<std::pair<std::string, std::string>> posts; // (method, body)
    std::vector<std::string> downloads;
    bool saw_auth{false};
    Result<std::string> get(const HttpRequest& r) override {
        if (r.url.ends_with("/hello")) return std::string(R"({"userName":"tester"})");
        return make_error(ErrorCode::NetworkError, "unexpected GET " + r.url);
    }
    Result<std::string> post(const HttpRequest& r, std::string_view, std::string_view body) override {
        const std::string method = r.url.substr(r.url.rfind('/') + 1);
        for (const auto& [k, v] : r.headers)
            if (k == "Authorization") saw_auth = true;
        posts.emplace_back(method, std::string(body));
        if (auto it = replies.find(method); it != replies.end()) return it->second;
        return make_error(ErrorCode::NetworkError, "unexpected POST " + method);
    }
    Status download(const HttpRequest& r, const fs::Path& dest) override {
        downloads.push_back(r.url);
        return fs::write_text_atomic(dest, "downloaded " + r.url);
    }
};
} // namespace

TEST_CASE("compute: the Kaggle provider speaks the Kernels RPC API") {
    TempDir t;
    JobStore store(t.path / "jobs");
    FakeHttp http;
    set_env("KAGGLE_CONFIG_DIR", (t.path / "nokaggle").string());
    unset_env("KAGGLE_API_TOKEN");
    unset_env("KAGGLE_USERNAME");
    unset_env("KAGGLE_KEY");
    KaggleProvider kaggle(http);

    http.replies["GetAcceleratorQuotaStatistics"] =
        R"({"gpuQuota":{"timeUsed":"698.5s","totalTimeAllowed":"108000s"},"quotaRefreshTime":"2026-12-26T00:00:00Z"})";
    const Capabilities c = kaggle.capabilities(true);
    CHECK(c.available);
    CHECK(c.remote);
    CHECK(c.gpus.size() == 2);
    CHECK(c.max_concurrent == 2);
    CHECK(c.quota_seconds_left == doctest::Approx(108000 - 698.5));
    CHECK(c.quota_resets == "2026-12-26T00:00:00Z");
    CHECK_FALSE(c.vulkan.has_value()); // unknown until a probe runs
    CHECK_FALSE(http.saw_auth);        // no credential configured: none is invented

    JobSpec s;
    s.workload = "texture.upscale";
    s.requirements.gpu = true;
    s.requirements.internet = true;
    s.requirements.max_runtime_s = 1200;
    REQUIRE(add_input(s, write_file(t.path / "tex.png", "png bytes")));
    auto job = store.create(s);
    REQUIRE(job);

    SUBCASE("the kernel embeds the job, inputs and worker, and no local paths") {
        auto src = kaggle.kernel_source(*job, store);
        REQUIRE(src);
        CHECK(src->find("GAMUT_EMBEDDED = True") != std::string::npos);
        CHECK(src->find("\"tex.png\": \"" + base64_encode(std::span<const std::uint8_t>(
                                                  reinterpret_cast<const std::uint8_t*>("png bytes"), 9))) != std::string::npos);
        CHECK(src->find("def run_embedded") != std::string::npos);
        CHECK(src->ends_with("run_embedded(GAMUT_JOB_B64, GAMUT_INPUTS_B64)\n"));
        CHECK(src->find(t.path.string()) == std::string::npos);
        const auto b64_start = src->find("GAMUT_JOB_B64 = \"") + 17;
        std::vector<std::uint8_t> manifest;
        REQUIRE(base64_decode(src->substr(b64_start, src->find('"', b64_start) - b64_start), manifest));
        const std::string m(manifest.begin(), manifest.end());
        CHECK(m.find(job->id) != std::string::npos);
        CHECK(m.find(t.path.string()) == std::string::npos);
        CHECK(worker_source().find("PROTOCOL = 1") != std::string_view::npos);
    }
    SUBCASE("submit pushes a private GPU script with a session time limit") {
        http.replies["SaveKernel"] = R"({"ref":"/code/tester/gamut-job-x","versionNumber":1})";
        auto ref = kaggle.submit(*job, store);
        REQUIRE(ref);
        CHECK(*ref == "gamut-job-" + job->id);
        const auto& [method, body] = http.posts.back();
        CHECK(method == "SaveKernel");
        auto v = json::parse(body);
        REQUIRE(v);
        CHECK((*v)["slug"].as_string_or("") == "tester/gamut-job-" + job->id);
        CHECK((*v)["isPrivate"].as_bool());
        CHECK((*v)["enableGpu"].as_bool());
        CHECK((*v)["enableInternet"].as_bool());
        CHECK((*v)["machineShape"].as_string_or("") == "NvidiaTeslaT4");
        CHECK((*v)["sessionTimeoutSeconds"].as_int() == 1200);
        CHECK((*v)["kernelType"].as_string_or("") == "script");
    }
    SUBCASE("the account session limit maps to Pending") {
        http.replies["SaveKernel"] = R"({"error":"Maximum batch GPU session count of 2 reached."})";
        auto ref = kaggle.submit(*job, store);
        REQUIRE_FALSE(ref);
        CHECK(ref.error().code == ErrorCode::Pending);
        CHECK(is_recoverable(ref.error().code));
    }
    SUBCASE("other API errors are not retried") {
        http.replies["SaveKernel"] = R"({"error":"Invalid slug"})";
        auto ref = kaggle.submit(*job, store);
        REQUIRE_FALSE(ref);
        CHECK_FALSE(is_recoverable(ref.error().code));
    }
    SUBCASE("status mapping") {
        Job j = *job;
        j.remote_ref = "gamut-job-" + j.id;
        http.replies["GetKernelSessionStatus"] = R"({"status":"RUNNING"})";
        CHECK(kaggle.poll(j, store)->state == JobState::Running);
        http.replies["GetKernelSessionStatus"] = R"({"status":"COMPLETE"})";
        CHECK(kaggle.poll(j, store)->state == JobState::Succeeded);
        http.replies["GetKernelSessionStatus"] = R"({"status":"ERROR","failureMessage":"machine lost"})";
        auto e = kaggle.poll(j, store);
        CHECK(e->state == JobState::Failed);
        CHECK(e->recoverable);
        CHECK(e->message == "machine lost");
        auto body = json::parse(http.posts.back().second);
        CHECK((*body)["userName"].as_string_or("") == "tester");
        CHECK((*body)["kernelSlug"].as_string_or("") == j.remote_ref);
    }
    SUBCASE("fetch downloads flat output files and keeps the session log") {
        Job j = *job;
        j.remote_ref = "gamut-job-" + j.id;
        http.replies["ListKernelSessionOutput"] =
            R"({"files":[{"fileName":"result.json","url":"https://storage.example/r"},{"fileName":"tex_x4.png","url":"https://storage.example/t"},{"fileName":"../evil","url":"https://storage.example/e"}],"log":"[{\"data\":\"hi\"}]"})";
        REQUIRE(kaggle.fetch(j, store));
        CHECK(http.downloads.size() == 2);
        CHECK(std::filesystem::exists(store.outputs_dir(j.id) / "tex_x4.png"));
        CHECK_FALSE(std::filesystem::exists(store.outputs_dir(j.id) / ".." / "evil"));
        CHECK(std::filesystem::exists(store.dir(j.id) / "remote_log.json"));
    }
    SUBCASE("a bearer token is sent when configured") {
        set_env("KAGGLE_API_TOKEN", "test-token-value");
        (void)kaggle.capabilities(true);
        CHECK(http.saw_auth);
        http.replies["SaveKernel"] = R"({"ref":"/code/tester/gamut-job-x","versionNumber":1})";
        REQUIRE(kaggle.submit(*job, store));
        for (const auto& [method, body] : http.posts) CHECK(body.find("test-token-value") == std::string::npos);
        for (const auto& e : std::filesystem::recursive_directory_iterator(t.path / "jobs"))
            if (e.is_regular_file()) CHECK(fs::read_text(e.path()).value_or("").find("test-token-value") == std::string::npos);
        unset_env("KAGGLE_API_TOKEN");
    }
    unset_env("KAGGLE_CONFIG_DIR");
}

TEST_CASE("compute: the Python worker runs the probe workload locally" * doctest::skip(std::getenv("GAMUT_SKIP_PYTHON") != nullptr)) {
    auto py = process::find_executable("python3");
#ifdef _WIN32
    py = make_error(ErrorCode::NotFound, "python3 on Windows CI may be the Store stub");
#endif
    if (!py) {
        MESSAGE("python3 not found; skipped");
        return;
    }
    TempDir t;
    JobStore store(t.path / "jobs");
    JobSpec s;
    s.workload = "probe";
    REQUIRE(add_input(s, write_file(t.path / "note.txt", "hello")));
    auto job = store.create(s);
    REQUIRE(job);
    const fs::Path jd = t.path / "worker_job";
    std::filesystem::create_directories(jd / "inputs");
    std::filesystem::copy_file(store.inputs_dir(job->id) / "note.txt", jd / "inputs" / "note.txt");
    REQUIRE(fs::write_text_atomic(jd / "job.json", json::stringify(to_json(*job))));
    const fs::Path worker = fs::Path(GAMUT_SOURCE_DIR) / "tools/compute/worker/gamut_worker.py";
    process::LaunchOptions lo;
    lo.args = {py.value(), worker.string(), jd.string(), store.outputs_dir(job->id).string()};
    lo.discard_stderr = true;
    auto child = process::ChildProcess::spawn(lo);
    REQUIRE(child);
    (*child)->close_stdin();
    while (true) {
        auto line = (*child)->read_line(60000);
        if (!line || !line->has_value()) break;
    }
    // The scheduler-side checks accept what the Python worker wrote.
    Scheduler sched(store);
    struct Done final : Provider {
        std::string name() const override { return "done"; }
        Capabilities capabilities(bool) override {
            Capabilities c;
            c.provider = "done";
            c.available = true;
            c.workloads = {"probe"};
            return c;
        }
        Result<std::string> submit(const Job& j, const JobStore&) override { return j.id; }
        Result<PollResult> poll(const Job&, const JobStore&) override { return PollResult{JobState::Succeeded, {}, false}; }
        Status cancel(const Job&) override { return {}; }
        Status fetch(const Job&, const JobStore&) override { return {}; }
    };
    Job running = *job;
    running.state = JobState::Running;
    running.provider = "done";
    running.started_unix = 1000;
    REQUIRE(store.save(running));
    sched.add_provider(std::make_shared<Done>());
    sched.tick(1001);
    const Job done = *store.load(job->id);
    INFO(done.error);
    CHECK(done.state == JobState::Succeeded);
    REQUIRE(done.outputs.size() == 1);
    CHECK(done.outputs[0].name == "probe.json");
    CHECK(done.metrics.is_object());
}

TEST_CASE("compute: the command line runs a local job end to end") {
    TempDir t;
    const std::string store = (t.path / "store").string();
    std::ostringstream out, err;
    CHECK(run_cli({}, out, err) == 2);
    CHECK(err.str().find("usage: gamut-compute") != std::string::npos);
    out.str(""), err.str("");
    CHECK(run_cli({"--store", store, "--local-only", "providers"}, out, err) == 0);
    CHECK(out.str().find("local    available") != std::string::npos);
    CHECK(out.str().find("kaggle") == std::string::npos); // --local-only never contacts a remote
    const std::string img = (t.path / "a.png").string();
    REQUIRE(fs::write_atomic(img, encode_png(gradient(16, 16))));
    out.str("");
    CHECK(run_cli({"--store", store, "--local-only", "submit", "texture.upscale", "--input", img, "--param", "scale=2", "--wait", "60"}, out, err) == 0);
    CHECK(out.str().find("succeeded texture.upscale") != std::string::npos);
    CHECK(out.str().find("outputs") != std::string::npos);
    const std::string id = out.str().substr(0, out.str().find('\n'));
    out.str("");
    CHECK(run_cli({"--store", store, "--local-only", "list"}, out, err) == 0);
    CHECK(out.str().find(id) != std::string::npos);
    out.str("");
    CHECK(run_cli({"--store", store, "--local-only", "log", id}, out, err) == 0);
    CHECK(out.str().find("succeeded on local") != std::string::npos);
    CHECK(run_cli({"--store", store, "--local-only", "submit", "texture.upscale", "--param", "noequals"}, out, err) == 2);
    // Numbers must be whole and in range: atoi read "1h" as 1 and wrapped "-5" (ADR-1409).
    for (const char* bad : {"1h", "-5", "", "99999999999999999999"}) {
        CAPTURE(bad);
        std::ostringstream o, e;
        CHECK(run_cli({"--store", store, "--local-only", "submit", "texture.upscale", "--max-runtime", bad}, o, e) == 2);
        CHECK(e.str().find("--max-runtime needs a whole number") != std::string::npos);
        CHECK(run_cli({"--store", store, "--local-only", "submit", "texture.upscale", "--attempts", bad}, o, e) == 2);
        CHECK(run_cli({"--store", store, "--local-only", "wait", id, "--timeout", bad}, o, e) == 2);
    }
    CHECK(run_cli({"--store", store, "--local-only", "status", "nope"}, out, err) == 1);
    {
        // Help never submits: neither `submit --help` nor a flag where the workload goes queues a job.
        std::ostringstream o2, e2;
        CHECK(run_cli({"--store", store, "--local-only", "submit", "--help"}, o2, e2) == 0);
        CHECK(o2.str().find("usage: gamut-compute") != std::string::npos);
        CHECK(run_cli({"--store", store, "--local-only", "submit", "--gpu", "texture.upscale"}, o2, e2) == 2);
        std::ostringstream lo, le;
        CHECK(run_cli({"--store", store, "--local-only", "list"}, lo, le) == 0);
        CHECK(lo.str().find("--help") == std::string::npos);
        CHECK(lo.str().find("--gpu") == std::string::npos);
    }
}
