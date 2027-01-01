// SPDX-License-Identifier: Apache-2.0
// The messages between a crashing process and its out-of-process crash handler
// (apps/crash_handler, ADR-2620). The game starts `gamut_crash_handler` when a crash::Session
// starts; on a fatal signal or exception it sends one Request and waits for the Reply while the
// handler suspends it, reads its threads and memory from outside and writes a minidump.
// Plain data only: both sides are built from the same source, and the fatal path must not
// allocate.
#pragma once
#include <cstdint>

namespace gamut::crash::protocol {

inline constexpr std::uint32_t kMagic = 0x48524347u; // "GCRH"
inline constexpr std::uint32_t kVersion = 1;
inline constexpr std::uint8_t kReady = 0x52;         // sent once by the handler when it is listening

struct Request {
    std::uint32_t magic{kMagic};
    std::uint32_t version{kVersion};
    std::uint64_t pid{0};
    std::uint64_t tid{0};             // the crashing thread (Linux tid, Windows thread id, Mach thread port)
    std::int32_t signo{0};            // POSIX signal; Windows: 0
    std::int32_t code{0};             // si_code; Windows: the exception code
    std::uint64_t fault_address{0};
    std::uint64_t context_address{0}; // ucontext_t* (POSIX) or EXCEPTION_POINTERS* (Windows) in the crashing process
    std::int64_t unix_time{0};        // the dump is named crash-<unix_time>-<pid>-<app>.dmp
};

struct Reply {
    std::uint32_t magic{kMagic};
    std::int32_t status{0};    // 0: the dump was written
    std::int64_t unix_time{0}; // the dump's name stamp (macOS, where the handler picks it)
};

// Windows: the game and the handler share this block through an inherited file mapping, with
// two inherited auto-reset events: "request" (game to handler) and "done" (handler to game,
// also set once when the handler is ready).
struct Shared {
    Request request;
    Reply reply;
    std::uint32_t quit{0}; // set with "request" when the session ends normally
};

} // namespace gamut::crash::protocol
