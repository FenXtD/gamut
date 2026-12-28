// SPDX-License-Identifier: Apache-2.0
// Command-line front end shared by `gamut-compute` and `gamut compute` (ADR-0508).
#include "gamut/compute/compute.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <format>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

namespace gamut::compute {

namespace {
// Whole-string integer in [lo, hi]: atoi took "1h" as 1, wrapped "-5" through uint32 and was
// undefined on overflow (ADR-1409).
template <typename T> bool parse_flag(const std::string& text, std::int64_t lo, std::int64_t hi, T& out) {
    std::int64_t v = 0;
    const auto r = std::from_chars(text.data(), text.data() + text.size(), v);
    if (text.empty() || r.ec != std::errc{} || r.ptr != text.data() + text.size() || v < lo || v > hi) return false;
    out = static_cast<T>(v);
    return true;
}
void usage_text(std::ostream& err) {
    err << (
        "usage: gamut-compute [--store DIR] [--local-only] [--direct-downloads] <command> ...\n"
        "  providers [--refresh]          providers, GPUs, concurrency limits and GPU quota\n"
        "  submit <workload> [--input FILE]... [--param KEY=VALUE]... [--gpu] [--internet]\n"
        "         [--provider NAME] [--priority N] [--max-runtime S] [--attempts N] [--label TEXT]\n"
        "         [--no-fallback] [--wait SECONDS]\n"
        "  status <id> | log <id> | cancel <id> | script <id> | list\n"
        "  tick                           one scheduling pass (poll, fetch, start queued jobs)\n"
        "  wait <id> [--timeout S] [--poll S]\n"
        "Workloads: probe, texture.upscale (Real-ESRGAN on GPU; bicubic CPU fallback), image.compare (local),\n"
        "           engine.test (remote: build a commit and run the GPU test suites on the NVIDIA Vulkan driver).\n");
}

fs::Path default_store() {
    if (const char* d = std::getenv("GAMUT_COMPUTE_STORE")) return d;
    if (const char* h = std::getenv("HOME")) return fs::Path(h) / ".gamut" / "compute";
    if (const char* h = std::getenv("USERPROFILE")) return fs::Path(h) / ".gamut" / "compute";
    return "gamut-compute";
}

void print_job(std::ostream& out, const Job& j) {
    out << std::format("{}  {:<9} {:<16} provider={} attempts={}{}\n", j.id, to_string(j.state), j.spec.workload,
                             j.provider.empty() ? "-" : j.provider, j.attempts, j.spec.label.empty() ? "" : "  " + j.spec.label);
    if (!j.error.empty()) out << "  " << (is_finished(j.state) ? "error: " : "note: ") << j.error << "\n";
}

void print_detail(std::ostream& out, const Job& j, const JobStore& store) {
    print_job(out, j);
    for (const JobOutput& o : j.outputs)
        out << std::format("  output {} ({} bytes) blake2b {}\n", (store.outputs_dir(j.id) / o.name).string(), o.size, o.hash);
    if (j.metrics.is_object() && j.metrics.size() > 0) out << "  metrics " << json::stringify(j.metrics, true) << "\n";
}
} // namespace

int run_cli(const std::vector<std::string>& a, std::ostream& out, std::ostream& err) {
    out << std::unitbuf; // progress stays visible when redirected to a log
    // Help anywhere prints the usage and does nothing else (`submit --help` used to queue a job
    // for a workload called "--help").
    for (const std::string& s : a)
        if (s == "-h" || s == "--help") return usage_text(out), 0;
    fs::Path store_dir = default_store();
    bool local_only = false, direct = false;
    std::size_t i = 0;
    for (; i < a.size() && a[i].rfind("--", 0) == 0; ++i) {
        if (a[i] == "--store" && i + 1 < a.size()) store_dir = a[++i];
        else if (a[i] == "--local-only") local_only = true;
        else if (a[i] == "--direct-downloads") direct = true;
        else return usage_text(err), 2;
    }
    if (i >= a.size()) return usage_text(err), 2;
    const std::string& cmd = a[i++];
    const auto rest = [&](std::size_t k) -> const std::string* { return i + k < a.size() ? &a[i + k] : nullptr; };

    JobStore store(store_dir);
    Scheduler sched(store);
    auto local = std::make_shared<LocalProvider>(std::max(1u, std::thread::hardware_concurrency() / 2));
    register_builtin_workloads(*local);
    sched.add_provider(local);
    std::unique_ptr<HttpTransport> http;
    if (!local_only) {
        http = make_curl_transport();
        KaggleOptions ko;
        ko.direct_downloads = direct;
        sched.add_provider(std::make_shared<KaggleProvider>(*http, ko));
    }

    if (cmd == "providers") {
        const bool refresh = rest(0) && *rest(0) == "--refresh";
        for (const auto& p : sched.providers()) {
            const Capabilities c = p->capabilities(refresh);
            out << std::format("{:<8} {}  {}\n", c.provider, c.available ? "available  " : "unavailable", c.reason);
            for (std::size_t g = 0; g < c.gpus.size(); ++g)
                out << std::format("         gpu{} {} {} MB (separate memory)\n", g, c.gpus[g].name, c.gpus[g].vram_mb);
            out << std::format("         concurrent sessions <= {}; cuda {}; vulkan {}\n", c.max_concurrent, c.cuda ? "yes" : "no",
                                     c.vulkan ? (*c.vulkan ? "yes" : "no") : "unknown (run the probe workload)");
            if (c.quota_seconds_left >= 0)
                out << std::format("         GPU quota left {:.1f} h, resets {}\n", c.quota_seconds_left / 3600.0, c.quota_resets);
            std::string w;
            for (const auto& s : c.workloads) w += (w.empty() ? "" : ", ") + s;
            out << "         workloads: " << w << "\n";
        }
        return 0;
    }
    if (cmd == "submit") {
        if (!rest(0) || rest(0)->starts_with("-")) return usage_text(err), 2;
        JobSpec spec;
        spec.workload = a[i++];
        std::int64_t wait_s = -1;
        for (; i < a.size(); ++i) {
            const std::string& f = a[i];
            const std::string* v = i + 1 < a.size() ? &a[i + 1] : nullptr;
            if (f == "--gpu") spec.requirements.gpu = true;
            else if (f == "--internet") spec.requirements.internet = true;
            else if (f == "--no-fallback") spec.allow_local_fallback = false;
            else if (!v) return usage_text(err), 2;
            else if (f == "--input") {
                if (auto st = add_input(spec, *v); !st) {
                    err << "gamut-compute: " << st.error().message << "\n";
                    return 1;
                }
                ++i;
            } else if (f == "--param") {
                const auto eq = v->find('=');
                if (eq == std::string::npos) return usage_text(err), 2;
                auto parsed = json::parse(v->substr(eq + 1));
                spec.params.set(v->substr(0, eq), parsed ? *parsed : json::Value{v->substr(eq + 1)});
                ++i;
            } else if (f == "--provider") spec.provider = *v, ++i;
            else if (f == "--priority" || f == "--max-runtime" || f == "--attempts" || f == "--wait") {
                const bool ok = f == "--priority"      ? parse_flag(*v, -1000000, 1000000, spec.priority)
                                : f == "--max-runtime" ? parse_flag(*v, 1, 0xFFFFFFFF, spec.requirements.max_runtime_s)
                                : f == "--attempts"    ? parse_flag(*v, 1, 1000, spec.max_attempts)
                                                       : parse_flag(*v, 0, 365LL * 24 * 3600, wait_s);
                if (!ok) {
                    err << "gamut-compute: " << f << " needs a whole number, got '" << *v << "'\n";
                    return 2;
                }
                ++i;
            } else if (f == "--label") spec.label = *v, ++i;
            else return usage_text(err), 2;
        }
        auto job = sched.submit(spec);
        if (!job) {
            err << "gamut-compute: " << job.error().message << "\n";
            return 1;
        }
        out << job->id << "\n";
        if (wait_s < 0) {
            sched.tick();
            return 0;
        }
        const std::int64_t poll = (spec.requirements.gpu || (!spec.provider.empty() && spec.provider != "local")) ? 20 : 1;
        auto done = sched.wait(job->id, wait_s, poll, [&out](const Job& j) { print_job(out, j); });
        if (!done) return 1;
        print_detail(out, *done, store);
        return done->state == JobState::Succeeded ? 0 : 1;
    }
    if (cmd == "list") {
        for (const Job& j : store.list()) print_job(out, j);
        return 0;
    }
    if (cmd == "tick") {
        out << sched.tick() << " job(s) changed\n";
        return 0;
    }
    if (!rest(0)) return usage_text(err), 2;
    const std::string id = *rest(0);
    if (cmd == "status") {
        auto j = store.load(id);
        if (!j) return err << "gamut-compute: " << j.error().message << "\n", 1;
        print_detail(out, *j, store);
        return 0;
    }
    if (cmd == "log") {
        out << store.read_log(id);
        return 0;
    }
    if (cmd == "cancel") {
        auto st = sched.cancel(id);
        if (!st) return err << "gamut-compute: " << st.error().message << "\n", 1;
        return 0;
    }
    if (cmd == "script") {
        auto j = store.load(id);
        if (!j || !http) return 1;
        KaggleProvider k(*http);
        auto src = k.kernel_source(*j, store);
        if (!src) return err << "gamut-compute: " << src.error().message << "\n", 1;
        out << *src;
        return 0;
    }
    if (cmd == "wait") {
        std::int64_t timeout = 3600, poll = 20;
        for (std::size_t k = i + 1; k + 1 < a.size(); k += 2) {
            // Bounded so seconds-to-nanoseconds in Scheduler::wait cannot overflow (ADR-1409).
            if ((a[k] == "--timeout" && !parse_flag(a[k + 1], 0, 365LL * 24 * 3600, timeout)) ||
                (a[k] == "--poll" && !parse_flag(a[k + 1], 1, 24 * 3600, poll))) {
                err << "gamut-compute: " << a[k] << " needs a whole number, got '" << a[k + 1] << "'\n";
                return 2;
            }
        }
        auto done = sched.wait(id, timeout, poll, [&out](const Job& j) { print_job(out, j); });
        if (!done) return err << "gamut-compute: " << done.error().message << "\n", 1;
        print_detail(out, *done, store);
        return is_finished(done->state) ? (done->state == JobState::Succeeded ? 0 : 1) : 3;
    }
    return usage_text(err), 2;
}

} // namespace gamut::compute
