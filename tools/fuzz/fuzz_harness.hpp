// SPDX-License-Identifier: Apache-2.0
// Shared driver for the mutation fuzzers in tools/fuzz (ADR-2300). Each fuzzer hands every input
// it is about to run to Harness::input(). When AddressSanitizer or UBSan reports an error (or
// ASan catches a crash or abort), the sanitizer death callback writes that input to
// $GAMUT_FUZZ_ARTIFACTS (default: the current directory) as <fuzzer>-<target>-seed<seed>.bin,
// with a .txt beside it giving the replay command, so CI can upload a reproducer instead of only
// a stack trace. Usage of every fuzzer:
//   <fuzzer> <iterations> <seed> [extra args...]   mutation run
//   <fuzzer> --replay <target> <file>               run one saved input through <target>
// $GAMUT_FUZZ_SECONDS, when set, is a time budget: time_up() turns true once it is spent, so a
// CI job stops cleanly with a report of how far it got instead of hitting the job timeout.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#if defined(__has_include)
#if __has_include(<sanitizer/common_interface_defs.h>)
#include <sanitizer/common_interface_defs.h>
#define GAMUT_FUZZ_HAVE_DEATH_CALLBACK 1
#endif
#endif
#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace gamut::fuzz {

class Harness {
public:
    // argv[1] is the iteration count or --replay, argv[2] the seed or the replay target.
    Harness(const char* fuzzer, int argc, char** argv) : fuzzer_(fuzzer) {
        if (argc >= 4 && std::string_view(argv[1]) == "--replay") {
            replay_target_ = argv[2];
            std::ifstream f(argv[3], std::ios::binary);
            if (!f) {
                std::fprintf(stderr, "%s: cannot read %s\n", fuzzer, argv[3]);
                std::exit(2);
            }
            replay_data_.assign(std::istreambuf_iterator<char>(f), {});
            return;
        }
        if (argc < 3) {
            std::fprintf(stderr, "usage: %s <iterations> <seed> [args...]\n       %s --replay <target> <file>\n", fuzzer,
                         fuzzer);
            std::exit(2);
        }
        iterations_ = std::strtol(argv[1], nullptr, 10);
        seed_ = std::strtoul(argv[2], nullptr, 10);
        if (const char* s = std::getenv("GAMUT_FUZZ_SECONDS"); s && *s) budget_s_ = std::strtod(s, nullptr);
        const char* dir = std::getenv("GAMUT_FUZZ_ARTIFACTS");
        std::snprintf(path_, sizeof path_, "%s%s%s-", dir && *dir ? dir : "", dir && *dir ? "/" : "", fuzzer);
        instance() = this;
#ifdef GAMUT_FUZZ_HAVE_DEATH_CALLBACK
        __sanitizer_set_death_callback(&Harness::on_death);
#endif
        start_ = std::chrono::steady_clock::now();
    }
    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;
    ~Harness() {
        if (instance() == this) instance() = nullptr;
    }

    bool replaying() const noexcept { return !replay_target_.empty(); }
    std::string_view replay_target() const noexcept { return replay_target_; }
    const std::string& replay_data() const noexcept { return replay_data_; }
    long iterations() const noexcept { return iterations_; }
    unsigned long seed() const noexcept { return seed_; }

    // Records the input about to run under `target` (a name --replay accepts). Only pointers are
    // stored: the input must stay alive until the next call.
    void input(const char* target, const void* data, std::size_t size) noexcept {
        target_ = target;
        data_ = data;
        size_ = size;
        ++count_;
    }
    void input(const char* target, std::string_view s) noexcept { input(target, s.data(), s.size()); }

    // True once the $GAMUT_FUZZ_SECONDS budget is spent. Checked every 256 inputs.
    bool time_up() noexcept {
        if (budget_s_ <= 0) return false;
        if (stopped_) return true;
        if ((count_ & 255) != 0) return false;
        const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - start_;
        if (spent.count() < budget_s_) return false;
        stopped_ = true;
        std::printf("%s: time budget of %.0f s spent after %llu inputs\n", fuzzer_, budget_s_,
                    static_cast<unsigned long long>(count_));
        return true;
    }
    unsigned long long inputs_run() const noexcept { return count_; }

    // Throws away the recorded input, for code that runs between inputs.
    void clear() noexcept { data_ = nullptr; }

private:
    static Harness*& instance() noexcept {
        static Harness* h = nullptr;
        return h;
    }

#ifdef GAMUT_FUZZ_HAVE_DEATH_CALLBACK
    // Runs inside the sanitizer's failure path, so it sticks to open/write.
    static void on_death() {
        Harness* h = instance();
        if (!h || !h->data_) return;
        char base[600];
        std::snprintf(base, sizeof base, "%s%s-seed%lu", h->path_, h->target_, h->seed_);
        char bin[640], txt[640];
        std::snprintf(bin, sizeof bin, "%s.bin", base);
        std::snprintf(txt, sizeof txt, "%s.txt", base);
        write_file(bin, h->data_, h->size_);
        char note[1600];
        const int n = std::snprintf(note, sizeof note,
                                    "fuzzer: %s\ntarget: %s\nseed: %lu\niterations: %ld\ninput number: %llu\nsize: %zu\n"
                                    "replay: %s --replay %s %s\n",
                                    h->fuzzer_, h->target_, h->seed_, h->iterations_,
                                    static_cast<unsigned long long>(h->count_), h->size_, h->fuzzer_, h->target_, bin);
        if (n > 0) write_file(txt, note, static_cast<std::size_t>(n) < sizeof note ? static_cast<std::size_t>(n) : sizeof note - 1);
        std::fprintf(stderr, "%s: reproducer written to %s\n", h->fuzzer_, bin);
    }
    static void write_file(const char* path, const void* data, std::size_t size) {
#if defined(__unix__) || defined(__APPLE__)
        const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return;
        const char* p = static_cast<const char*>(data);
        while (size > 0) {
            const ssize_t w = ::write(fd, p, size);
            if (w <= 0) break;
            p += w;
            size -= static_cast<std::size_t>(w);
        }
        ::close(fd);
#else
        if (std::FILE* f = std::fopen(path, "wb")) {
            std::fwrite(data, 1, size, f);
            std::fclose(f);
        }
#endif
    }
#endif

    const char* fuzzer_;
    std::string replay_target_, replay_data_;
    long iterations_ = 0;
    unsigned long seed_ = 0;
    double budget_s_ = 0;
    bool stopped_ = false;
    char path_[512] = {};
    const char* target_ = "";
    const void* data_ = nullptr;
    std::size_t size_ = 0;
    unsigned long long count_ = 0;
    std::chrono::steady_clock::time_point start_{};
};

} // namespace gamut::fuzz
