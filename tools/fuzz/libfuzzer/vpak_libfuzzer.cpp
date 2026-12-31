// SPDX-License-Identifier: Apache-2.0
// Coverage-guided fuzzing (libFuzzer, ADR-2497) of the `.vpak` reader: pack::Pack::open, every
// entry read (stored and zstd, checksums and signatures), the layer manifest and content_id, with
// engine/core/src/pack.cpp instrumented. Built and run by tools/fuzz/libfuzzer.sh; the stored
// corpus is tools/fuzz/corpus/vpak, written by tools/fuzz/libfuzzer/make_vpak_seeds.cpp.
// Pack::open reads a file, so each input goes into an in-memory file (memfd) opened by path.
#include "gamut/core/pack.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

#include <sys/mman.h>
#include <unistd.h>

using namespace gamut;

namespace {
int memfd() {
    static const int fd = memfd_create("gamut-vpak-fuzz", 0);
    return fd;
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const int fd = memfd();
    if (fd < 0 || ftruncate(fd, 0) != 0) return 0;
    for (std::size_t done = 0; done < size;) {
        const ssize_t n = pwrite(fd, data + done, size - done, static_cast<off_t>(done));
        if (n <= 0) return 0;
        done += static_cast<std::size_t>(n);
    }
    const std::string path = "/proc/self/fd/" + std::to_string(fd);
    pack::OpenOptions options;
    options.require_signature = size > 0 && (data[size - 1] & 1) != 0;
    auto pack = pack::Pack::open(path, options);
    if (!pack) return 0;
    const pack::Pack& p = **pack;
    for (const auto& e : p.entries()) (void)p.read(e.path, 1u << 24);
    (void)p.list("a");
    (void)pack::content_id(p);
    (void)pack::read_layer(p);
    return 0;
}
