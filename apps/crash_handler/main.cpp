// SPDX-License-Identifier: Apache-2.0
// gamut_crash_handler: the out-of-process crash handler (ADR-2620). crash::Session starts it
// with one end of a socket pair; when the game hits a fatal signal it sends a protocol::Request
// and blocks. The handler then stops every thread of the game with ptrace, reads registers,
// stacks, modules and maps from outside the damaged process, writes
// crashes/crash-<time>-<pid>-<app>.dmp, lets the threads go and replies. The in-process text
// report (ADR-0072) is still written afterwards, so a missing handler costs only the dump.
// Usage: gamut_crash_handler --fd N --pid P --dir DIR --app NAME [--keep K]
#include "minidump.hpp"

#include "gamut/core/crash_handler_protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#if defined(__linux__)
#include <dirent.h>
#include <elf.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <thread>
#include <unistd.h>
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#include <shellapi.h>
#endif

namespace ch = gamut::crashhandler;
namespace proto = gamut::crash::protocol;
namespace fs = std::filesystem;

namespace {

struct Args {
    int fd{-1};
    long long pid{0};
    std::string dir, app{"gamut"};
    int keep{10};
    std::uint64_t process{0}, request{0}, done{0}, shared{0}; // Windows: inherited handles
    std::string service;                                      // macOS: bootstrap name to check in under
};

// The crash folder; arguments are UTF-8 on every platform.
[[maybe_unused]] fs::path dir_path(const Args& a) { return fs::path(std::u8string(a.dir.begin(), a.dir.end())); }

bool parse(int argc, char** argv, Args& a) {
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i], v = argv[i + 1];
        if (k == "--fd") a.fd = std::atoi(v.c_str());
        else if (k == "--pid") a.pid = std::atoll(v.c_str());
        else if (k == "--dir") a.dir = v;
        else if (k == "--app") a.app = v;
        else if (k == "--keep") a.keep = std::max(1, std::atoi(v.c_str()));
        else if (k == "--process") a.process = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--request") a.request = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--done") a.done = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--shared") a.shared = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "--service") a.service = v;
        else return false;
    }
#if defined(_WIN32)
    return a.pid > 0 && !a.dir.empty() && a.process && a.request && a.done && a.shared;
#elif defined(__APPLE__)
    return a.fd >= 0 && a.pid > 0 && !a.dir.empty() && !a.service.empty();
#else
    return a.fd >= 0 && a.pid > 0 && !a.dir.empty();
#endif
}

[[maybe_unused]] std::string dump_name(const Args& a, std::int64_t t) {
    return "crash-" + std::to_string(t) + "-" + std::to_string(a.pid) + "-" + a.app + ".dmp";
}

// Keeps the newest `keep` minidumps, as the session does for text reports.
[[maybe_unused]] void prune(const Args& a) {
    std::error_code ec;
    std::vector<fs::path> dumps;
    for (const auto& e : fs::directory_iterator(dir_path(a), ec))
        if (e.path().extension() == ".dmp") dumps.push_back(e.path());
    std::sort(dumps.begin(), dumps.end());
    while (dumps.size() > static_cast<std::size_t>(a.keep)) {
        fs::remove(dumps.front(), ec);
        dumps.erase(dumps.begin());
    }
}

[[maybe_unused]] bool write_file(const fs::path& p, const std::vector<std::uint8_t>& bytes) {
    const fs::path tmp = p.string() + ".part";
    {
        std::ofstream f(tmp, std::ios::binary);
        if (!f) return false;
        f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!f) return false;
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);
    return !ec;
}

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))

std::string slurp(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

// Reads `n` bytes at `addr` of the stopped process; returns the bytes actually read.
std::vector<std::uint8_t> read_memory(pid_t pid, std::uint64_t addr, std::size_t n) {
    std::vector<std::uint8_t> out(n);
    std::size_t done = 0;
    while (done < n) {
        iovec local{out.data() + done, n - done};
        iovec remote{reinterpret_cast<void*>(addr + done), n - done};
        const ssize_t r = process_vm_readv(pid, &local, 1, &remote, 1, 0);
        if (r <= 0) break;
        done += static_cast<std::size_t>(r);
    }
    out.resize(done);
    return out;
}

struct Mapping {
    std::uint64_t start, end, offset;
    std::string perms, path;
};

std::vector<Mapping> parse_maps(const std::string& maps) {
    std::vector<Mapping> out;
    std::istringstream in(maps);
    std::string line;
    while (std::getline(in, line)) {
        Mapping m{};
        char perms[8] = {0};
        unsigned long long s = 0, e = 0, off = 0;
        int consumed = 0;
        if (std::sscanf(line.c_str(), "%llx-%llx %7s %llx %*s %*s%n", &s, &e, perms, &off, &consumed) < 4) continue;
        m.start = s;
        m.end = e;
        m.offset = off;
        m.perms = perms;
        std::string rest = line.substr(static_cast<std::size_t>(consumed));
        const auto p = rest.find_first_not_of(' ');
        m.path = p == std::string::npos ? "" : rest.substr(p);
        out.push_back(m);
    }
    return out;
}

const Mapping* mapping_of(const std::vector<Mapping>& maps, std::uint64_t addr) {
    for (const Mapping& m : maps)
        if (addr >= m.start && addr < m.end) return &m;
    return nullptr;
}

// The GNU build id of the ELF image mapped at `base`, read from the stopped process.
std::vector<std::uint8_t> build_id(pid_t pid, std::uint64_t base) {
    const auto eh = read_memory(pid, base, sizeof(Elf64_Ehdr));
    if (eh.size() < sizeof(Elf64_Ehdr) || std::memcmp(eh.data(), ELFMAG, SELFMAG) != 0) return {};
    Elf64_Ehdr h;
    std::memcpy(&h, eh.data(), sizeof h);
    if (h.e_ident[EI_CLASS] != ELFCLASS64 || h.e_phentsize != sizeof(Elf64_Phdr) || h.e_phnum > 256) return {};
    const auto ph = read_memory(pid, base + h.e_phoff, h.e_phnum * sizeof(Elf64_Phdr));
    if (ph.size() < h.e_phnum * sizeof(Elf64_Phdr)) return {};
    // PT_NOTE addresses are virtual; the load bias is base minus the first PT_LOAD's vaddr.
    std::uint64_t first_load = ~0ull;
    for (int i = 0; i < h.e_phnum; ++i) {
        Elf64_Phdr p;
        std::memcpy(&p, ph.data() + i * sizeof p, sizeof p);
        if (p.p_type == PT_LOAD && p.p_vaddr < first_load) first_load = p.p_vaddr & ~0xfffull;
    }
    if (first_load == ~0ull) first_load = 0;
    for (int i = 0; i < h.e_phnum; ++i) {
        Elf64_Phdr p;
        std::memcpy(&p, ph.data() + i * sizeof p, sizeof p);
        if (p.p_type != PT_NOTE || p.p_memsz > 64 * 1024) continue;
        const auto notes = read_memory(pid, base - first_load + p.p_vaddr, p.p_memsz);
        std::size_t at = 0;
        while (at + sizeof(Elf64_Nhdr) <= notes.size()) {
            Elf64_Nhdr n;
            std::memcpy(&n, notes.data() + at, sizeof n);
            const std::size_t name = at + sizeof n;
            const std::size_t desc = name + ((n.n_namesz + 3u) & ~3u);
            if (desc + n.n_descsz > notes.size()) break;
            if (n.n_type == NT_GNU_BUILD_ID && n.n_namesz == 4 && std::memcmp(notes.data() + name, "GNU", 4) == 0)
                return {notes.begin() + static_cast<std::ptrdiff_t>(desc), notes.begin() + static_cast<std::ptrdiff_t>(desc + n.n_descsz)};
            at = desc + ((n.n_descsz + 3u) & ~3u);
        }
    }
    return {};
}

// One module per file-backed image: from its first (offset 0) mapping to the end of its last.
std::vector<ch::ModuleRecord> modules(pid_t pid, const std::vector<Mapping>& maps) {
    std::vector<ch::ModuleRecord> out;
    for (std::size_t i = 0; i < maps.size(); ++i) {
        const Mapping& m = maps[i];
        if (m.offset != 0 || m.path.empty() || m.path[0] != '/') continue;
        std::uint64_t end = m.end;
        bool executable = m.perms.find('x') != std::string::npos;
        for (std::size_t j = i + 1; j < maps.size() && maps[j].path == m.path; ++j) {
            end = maps[j].end;
            executable = executable || maps[j].perms.find('x') != std::string::npos;
        }
        if (!executable) continue;
        const auto magic = read_memory(pid, m.start, 4);
        if (magic.size() < 4 || std::memcmp(magic.data(), ELFMAG, SELFMAG) != 0) continue;
        ch::ModuleRecord r;
        r.base = m.start;
        r.size = static_cast<std::uint32_t>(std::min<std::uint64_t>(end - m.start, 0xffffffffu));
        r.name = m.path;
        r.build_id = build_id(pid, m.start);
        out.push_back(std::move(r));
    }
    return out;
}

#if defined(__x86_64__)
// CONTEXT_AMD64 (1232 bytes) from general and x87/SSE registers.
std::vector<std::uint8_t> amd64_context(const user_regs_struct& r, const void* fxsave) {
    std::vector<std::uint8_t> c(1232, 0);
    const auto put32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(c.data() + at, &v, 4); };
    const auto put16 = [&](std::size_t at, std::uint16_t v) { std::memcpy(c.data() + at, &v, 2); };
    const auto put64 = [&](std::size_t at, std::uint64_t v) { std::memcpy(c.data() + at, &v, 8); };
    put32(48, 0x0010000Bu | (fxsave ? 0x8u : 0u)); // CONTEXT_AMD64 | CONTROL | INTEGER | SEGMENTS | FLOATING_POINT
    put16(56, static_cast<std::uint16_t>(r.cs));
    put16(58, static_cast<std::uint16_t>(r.ds));
    put16(60, static_cast<std::uint16_t>(r.es));
    put16(62, static_cast<std::uint16_t>(r.fs));
    put16(64, static_cast<std::uint16_t>(r.gs));
    put16(66, static_cast<std::uint16_t>(r.ss));
    put32(68, static_cast<std::uint32_t>(r.eflags));
    const std::uint64_t gp[16] = {r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi,
                                  r.r8,  r.r9,  r.r10, r.r11, r.r12, r.r13, r.r14, r.r15};
    for (int i = 0; i < 16; ++i) put64(120 + 8 * static_cast<std::size_t>(i), gp[i]);
    put64(248, r.rip);
    if (fxsave) {
        std::memcpy(c.data() + 256, fxsave, 512);
        std::uint32_t mxcsr = 0;
        std::memcpy(&mxcsr, static_cast<const std::uint8_t*>(fxsave) + 24, 4);
        put32(52, mxcsr);
    }
    return c;
}

// The registers of the crashing thread at the fault, from the ucontext_t the kernel passed to
// the signal handler (ptrace would show the handler's frame instead).
bool fault_context(pid_t pid, std::uint64_t uc_addr, user_regs_struct& regs, std::vector<std::uint8_t>& fx) {
    const auto raw = read_memory(pid, uc_addr, sizeof(ucontext_t));
    if (raw.size() < sizeof(ucontext_t)) return false;
    ucontext_t uc;
    std::memcpy(&uc, raw.data(), sizeof uc);
    const greg_t* g = uc.uc_mcontext.gregs;
    regs = {};
    regs.r8 = static_cast<unsigned long long>(g[REG_R8]);
    regs.r9 = static_cast<unsigned long long>(g[REG_R9]);
    regs.r10 = static_cast<unsigned long long>(g[REG_R10]);
    regs.r11 = static_cast<unsigned long long>(g[REG_R11]);
    regs.r12 = static_cast<unsigned long long>(g[REG_R12]);
    regs.r13 = static_cast<unsigned long long>(g[REG_R13]);
    regs.r14 = static_cast<unsigned long long>(g[REG_R14]);
    regs.r15 = static_cast<unsigned long long>(g[REG_R15]);
    regs.rdi = static_cast<unsigned long long>(g[REG_RDI]);
    regs.rsi = static_cast<unsigned long long>(g[REG_RSI]);
    regs.rbp = static_cast<unsigned long long>(g[REG_RBP]);
    regs.rbx = static_cast<unsigned long long>(g[REG_RBX]);
    regs.rdx = static_cast<unsigned long long>(g[REG_RDX]);
    regs.rax = static_cast<unsigned long long>(g[REG_RAX]);
    regs.rcx = static_cast<unsigned long long>(g[REG_RCX]);
    regs.rsp = static_cast<unsigned long long>(g[REG_RSP]);
    regs.rip = static_cast<unsigned long long>(g[REG_RIP]);
    regs.eflags = static_cast<unsigned long long>(g[REG_EFL]);
    const auto csgsfs = static_cast<std::uint64_t>(g[REG_CSGSFS]);
    regs.cs = csgsfs & 0xffff;
    regs.gs = (csgsfs >> 16) & 0xffff;
    regs.fs = (csgsfs >> 32) & 0xffff;
    if (uc.uc_mcontext.fpregs) fx = read_memory(pid, reinterpret_cast<std::uint64_t>(uc.uc_mcontext.fpregs), 512);
    return true;
}
#endif

// Stack bytes from just below the stack pointer (the red zone) to the end of its mapping.
void read_stack(pid_t pid, const std::vector<Mapping>& maps, std::uint64_t sp, ch::ThreadRecord& t) {
    const std::uint64_t start = sp >= 128 ? sp - 128 : sp;
    const Mapping* m = mapping_of(maps, start);
    if (!m) m = mapping_of(maps, sp);
    if (!m) return;
    const std::uint64_t from = std::max(start, m->start);
    const std::uint64_t to = std::min<std::uint64_t>(m->end, from + 256 * 1024);
    t.stack_start = from;
    t.stack = read_memory(pid, from, static_cast<std::size_t>(to - from));
}

std::vector<pid_t> threads_of(pid_t pid) {
    std::vector<pid_t> out;
    if (DIR* d = opendir(("/proc/" + std::to_string(pid) + "/task").c_str())) {
        while (dirent* e = readdir(d))
            if (e->d_name[0] != '.') out.push_back(static_cast<pid_t>(std::atoi(e->d_name)));
        closedir(d);
    }
    return out;
}

// Stops the game's threads, collects their state and writes the dump. Returns 0 on success.
int dump(const Args& a, const proto::Request& req) {
    const auto pid = static_cast<pid_t>(a.pid);
    std::vector<pid_t> attached;
    for (const pid_t tid : threads_of(pid)) {
        if (ptrace(PTRACE_ATTACH, tid, nullptr, nullptr) != 0) continue;
        int status = 0;
        if (waitpid(tid, &status, __WALL) == tid) attached.push_back(tid);
    }
    if (attached.empty()) {
        std::fprintf(stderr, "gamut_crash_handler: cannot attach to %d (errno %d)\n", pid, errno);
        return 1;
    }
    const std::string proc = "/proc/" + std::to_string(pid);
    ch::DumpContents d;
    d.platform = ch::kPlatformLinux;
    d.time_stamp = static_cast<std::uint32_t>(req.unix_time);
    d.maps = slurp(proc + "/maps");
    d.cmdline = slurp(proc + "/cmdline");
    d.status = slurp(proc + "/status");
    const std::vector<Mapping> maps = parse_maps(d.maps);
    const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    d.processors = static_cast<std::uint8_t>(std::clamp<long>(cpus, 1, 255));
    utsname u{};
    if (uname(&u) == 0) {
        d.os_version = std::string(u.sysname) + " " + u.release + " " + u.version + " " + u.machine;
        std::sscanf(u.release, "%u.%u.%u", &d.os_major, &d.os_minor, &d.os_build);
    }
    d.crashing_thread = static_cast<std::uint32_t>(req.tid);
    d.exception_code = static_cast<std::uint32_t>(req.signo);
    d.exception_flags = static_cast<std::uint32_t>(req.code);
    d.exception_address = req.fault_address;
#if defined(__x86_64__)
    d.cpu = ch::kCpuAmd64;
    for (const pid_t tid : attached) {
        ch::ThreadRecord t;
        t.id = static_cast<std::uint32_t>(tid);
        user_regs_struct regs{};
        std::vector<std::uint8_t> fx(512);
        bool have_fx = false;
        if (static_cast<std::uint64_t>(tid) == req.tid && req.context_address &&
            fault_context(pid, req.context_address, regs, fx)) {
            have_fx = fx.size() == 512;
        } else {
            if (ptrace(PTRACE_GETREGS, tid, nullptr, &regs) != 0) continue;
            user_fpregs_struct fp{};
            if (ptrace(PTRACE_GETFPREGS, tid, nullptr, &fp) == 0) {
                std::memcpy(fx.data(), &fp, std::min<std::size_t>(sizeof fp, 512));
                have_fx = true;
            }
        }
        t.context = amd64_context(regs, have_fx ? fx.data() : nullptr);
        read_stack(pid, maps, regs.rsp, t);
        if (t.id == d.crashing_thread) {
            d.exception_context = t.context;
            // The bytes around the faulting instruction, for disassembly.
            if (const Mapping* m = mapping_of(maps, regs.rip)) {
                const std::uint64_t rip = regs.rip;
                const std::uint64_t from = std::max<std::uint64_t>(m->start, rip >= 256 ? rip - 256 : 0);
                const std::uint64_t to = std::min<std::uint64_t>(m->end, rip + 256);
                d.memory.push_back({from, read_memory(pid, from, static_cast<std::size_t>(to - from))});
            }
        }
        d.threads.push_back(std::move(t));
    }
#else
    d.cpu = ch::kCpuArm64; // Linux arm64 dumps carry threads and modules without register contexts yet.
    for (const pid_t tid : attached) {
        ch::ThreadRecord t;
        t.id = static_cast<std::uint32_t>(tid);
        d.threads.push_back(std::move(t));
    }
#endif
    d.modules = modules(pid, maps);
    for (const pid_t tid : attached) ptrace(PTRACE_DETACH, tid, nullptr, nullptr);
    const fs::path out = dir_path(a) / dump_name(a, req.unix_time);
    if (!write_file(out, ch::write_minidump(d))) return 2;
    prune(a);
    std::fprintf(stderr, "gamut_crash_handler: minidump written to %s\n", out.string().c_str());
    return 0;
}

int serve(const Args& a) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, SIG_IGN); // a Ctrl-C in the terminal goes to the game; the handler waits for EOF
    const char ready = static_cast<char>(proto::kReady);
    if (send(a.fd, &ready, 1, MSG_NOSIGNAL) != 1) return 1;
    for (;;) {
        proto::Request req;
        std::size_t got = 0;
        while (got < sizeof req) {
            const ssize_t r = recv(a.fd, reinterpret_cast<char*>(&req) + got, sizeof req - got, 0);
            if (r == 0) return 0; // the game exited normally
            if (r < 0) {
                if (errno == EINTR) continue;
                return 1;
            }
            got += static_cast<std::size_t>(r);
        }
        proto::Reply reply;
        if (req.magic != proto::kMagic || req.version != proto::kVersion || static_cast<long long>(req.pid) != a.pid)
            reply.status = 3;
        else
            reply.status = dump(a, req);
        send(a.fd, &reply, sizeof reply, MSG_NOSIGNAL);
    }
}

#elif defined(_WIN32)

// MiniDumpWriteDump from this process: it suspends the game's threads and reads them with the
// game's exception pointers (which stay valid while the game waits for the reply).
int dump(const Args& a, HANDLE process, const proto::Request& req) {
    const fs::path out = dir_path(a) / dump_name(a, req.unix_time);
    const fs::path part = out.wstring() + L".part";
    HANDLE file = CreateFileW(part.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 2;
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = static_cast<DWORD>(req.tid);
    mei.ExceptionPointers = reinterpret_cast<PEXCEPTION_POINTERS>(static_cast<std::uintptr_t>(req.context_address));
    mei.ClientPointers = TRUE; // the pointers are in the game's address space
    const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory |
                                                 MiniDumpWithUnloadedModules | MiniDumpWithProcessThreadData);
    const BOOL ok = MiniDumpWriteDump(process, static_cast<DWORD>(a.pid), file, type, req.context_address ? &mei : nullptr, nullptr, nullptr);
    const DWORD err = ok ? 0 : GetLastError();
    CloseHandle(file);
    std::error_code ec;
    if (!ok) {
        fs::remove(part, ec);
        std::fprintf(stderr, "gamut_crash_handler: MiniDumpWriteDump failed (error %lu)\n", static_cast<unsigned long>(err));
        return 1;
    }
    fs::rename(part, out, ec);
    if (ec) return 2;
    prune(a);
    std::fprintf(stderr, "gamut_crash_handler: minidump written to %s\n", out.string().c_str());
    return 0;
}

int serve(const Args& a) {
    const auto h = [](std::uint64_t v) { return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(v)); };
    HANDLE process = h(a.process), request = h(a.request), done = h(a.done);
    auto* shared = static_cast<proto::Shared*>(MapViewOfFile(h(a.shared), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(proto::Shared)));
    if (!shared) return 1;
    SetEvent(done); // ready
    for (;;) {
        HANDLE wait[2] = {request, process};
        if (WaitForMultipleObjects(2, wait, FALSE, INFINITE) != WAIT_OBJECT_0) return 0; // the game exited
        if (shared->quit) return 0;
        const proto::Request req = shared->request;
        int status = 3;
        if (req.magic == proto::kMagic && req.version == proto::kVersion && static_cast<long long>(req.pid) == a.pid)
            status = dump(a, process, req);
        shared->reply.magic = proto::kMagic;
        shared->reply.status = status;
        SetEvent(done);
    }
}

#elif defined(__APPLE__) && TARGET_OS_OSX

// Reads `n` bytes at `addr` of the task, page by page, stopping at the first unreadable page.
std::vector<std::uint8_t> read_memory(task_t task, std::uint64_t addr, std::size_t n) {
    std::vector<std::uint8_t> out(n);
    std::size_t done = 0;
    while (done < n) {
        const std::uint64_t at = addr + done;
        const std::size_t chunk = std::min<std::size_t>(n - done, 0x4000 - (at & 0x3fff));
        mach_vm_size_t got = 0;
        if (mach_vm_read_overwrite(task, at, chunk, reinterpret_cast<mach_vm_address_t>(out.data() + done), &got) != KERN_SUCCESS ||
            got == 0)
            break;
        done += static_cast<std::size_t>(got);
    }
    out.resize(done);
    return out;
}

std::string read_string(task_t task, std::uint64_t addr) {
    std::string s;
    for (int block = 0; block < 8; ++block) {
        const auto bytes = read_memory(task, addr + s.size(), 256);
        if (bytes.empty()) break;
        for (const std::uint8_t c : bytes) {
            if (!c) return s;
            s.push_back(static_cast<char>(c));
        }
    }
    return s;
}

// One module from the Mach-O header at `base`: its __TEXT size and LC_UUID.
bool macho_module(task_t task, std::uint64_t base, ch::ModuleRecord& m) {
    const auto head = read_memory(task, base, sizeof(mach_header_64));
    if (head.size() < sizeof(mach_header_64)) return false;
    mach_header_64 h;
    std::memcpy(&h, head.data(), sizeof h);
    if (h.magic != MH_MAGIC_64 || h.sizeofcmds > 1024 * 1024) return false;
    const auto cmds = read_memory(task, base + sizeof h, h.sizeofcmds);
    std::size_t at = 0;
    for (std::uint32_t i = 0; i < h.ncmds && at + sizeof(load_command) <= cmds.size(); ++i) {
        load_command lc;
        std::memcpy(&lc, cmds.data() + at, sizeof lc);
        if (lc.cmdsize < sizeof lc || at + lc.cmdsize > cmds.size()) break;
        if (lc.cmd == LC_SEGMENT_64 && lc.cmdsize >= sizeof(segment_command_64)) {
            segment_command_64 seg;
            std::memcpy(&seg, cmds.data() + at, sizeof seg);
            if (std::strncmp(seg.segname, "__TEXT", 16) == 0) m.size = static_cast<std::uint32_t>(std::min<std::uint64_t>(seg.vmsize, 0xffffffffu));
        } else if (lc.cmd == LC_UUID && lc.cmdsize >= sizeof(uuid_command)) {
            uuid_command u;
            std::memcpy(&u, cmds.data() + at, sizeof u);
            m.build_id.assign(u.uuid, u.uuid + 16);
        }
        at += lc.cmdsize;
    }
    m.base = base;
    return m.size != 0;
}

std::vector<ch::ModuleRecord> modules(task_t task) {
    std::vector<ch::ModuleRecord> out;
    task_dyld_info_data_t info{};
    mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
    if (task_info(task, TASK_DYLD_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return out;
    const auto raw = read_memory(task, info.all_image_info_addr, sizeof(dyld_all_image_infos));
    if (raw.size() < sizeof(dyld_all_image_infos)) return out;
    dyld_all_image_infos all;
    std::memcpy(&all, raw.data(), sizeof all);
    const std::uint32_t n = std::min<std::uint32_t>(all.infoArrayCount, 4096);
    const auto images = read_memory(task, reinterpret_cast<std::uint64_t>(all.infoArray), n * sizeof(dyld_image_info));
    for (std::size_t i = 0; i + sizeof(dyld_image_info) <= images.size(); i += sizeof(dyld_image_info)) {
        dyld_image_info im;
        std::memcpy(&im, images.data() + i, sizeof im);
        ch::ModuleRecord m;
        m.name = read_string(task, reinterpret_cast<std::uint64_t>(im.imageFilePath));
        if (macho_module(task, reinterpret_cast<std::uint64_t>(im.imageLoadAddress), m)) out.push_back(std::move(m));
    }
    ch::ModuleRecord dyld;
    dyld.name = "/usr/lib/dyld";
    if (all.dyldImageLoadAddress && macho_module(task, reinterpret_cast<std::uint64_t>(all.dyldImageLoadAddress), dyld))
        out.push_back(std::move(dyld));
    return out;
}

// The thread's context in the minidump's layout, and its stack and instruction pointers.
bool thread_context(thread_t thread, std::vector<std::uint8_t>& c, std::uint64_t& sp, std::uint64_t& pc) {
    const auto put32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(c.data() + at, &v, 4); };
    const auto put64 = [&](std::size_t at, std::uint64_t v) { std::memcpy(c.data() + at, &v, 8); };
#if defined(__aarch64__) || defined(__arm64__)
    arm_thread_state64_t st{};
    mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(thread, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &n) != KERN_SUCCESS) return false;
    c.assign(912, 0); // CONTEXT_ARM64: flags, cpsr, x0..x28, fp, lr, sp, pc, then the vector registers
    put32(0, 0x00400003u); // CONTEXT_ARM64 | CONTROL | INTEGER
    put32(4, st.__cpsr);
    for (int i = 0; i < 29; ++i) put64(8 + 8 * static_cast<std::size_t>(i), st.__x[i]);
    put64(8 + 8 * 29, arm_thread_state64_get_fp(st));
    put64(8 + 8 * 30, arm_thread_state64_get_lr(st));
    sp = arm_thread_state64_get_sp(st);
    pc = arm_thread_state64_get_pc(st);
    put64(8 + 8 * 31, sp);
    put64(8 + 8 * 32, pc);
    arm_neon_state64_t fp{};
    mach_msg_type_number_t fn = ARM_NEON_STATE64_COUNT;
    if (thread_get_state(thread, ARM_NEON_STATE64, reinterpret_cast<thread_state_t>(&fp), &fn) == KERN_SUCCESS) {
        put32(0, 0x00400007u);
        std::memcpy(c.data() + 272, &fp.__v, 512);
        put32(784, fp.__fpcr);
        put32(788, fp.__fpsr);
    }
    return true;
#elif defined(__x86_64__)
    x86_thread_state64_t st{};
    mach_msg_type_number_t n = x86_THREAD_STATE64_COUNT;
    if (thread_get_state(thread, x86_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &n) != KERN_SUCCESS) return false;
    c.assign(1232, 0);
    put32(48, 0x0010000Bu);
    std::uint16_t cs = static_cast<std::uint16_t>(st.__cs), fs16 = static_cast<std::uint16_t>(st.__fs), gs = static_cast<std::uint16_t>(st.__gs);
    std::memcpy(c.data() + 56, &cs, 2);
    std::memcpy(c.data() + 62, &fs16, 2);
    std::memcpy(c.data() + 64, &gs, 2);
    put32(68, static_cast<std::uint32_t>(st.__rflags));
    const std::uint64_t gp[16] = {st.__rax, st.__rcx, st.__rdx, st.__rbx, st.__rsp, st.__rbp, st.__rsi, st.__rdi,
                                  st.__r8,  st.__r9,  st.__r10, st.__r11, st.__r12, st.__r13, st.__r14, st.__r15};
    for (int i = 0; i < 16; ++i) put64(120 + 8 * static_cast<std::size_t>(i), gp[i]);
    put64(248, st.__rip);
    sp = st.__rsp;
    pc = st.__rip;
    return true;
#else
    (void)thread, (void)c, (void)sp, (void)pc;
    return false;
#endif
}

std::uint32_t thread_id(thread_t thread) {
    thread_identifier_info_data_t id{};
    mach_msg_type_number_t n = THREAD_IDENTIFIER_INFO_COUNT;
    if (thread_info(thread, THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&id), &n) != KERN_SUCCESS) return thread;
    return static_cast<std::uint32_t>(id.thread_id);
}

// The crashing thread waits for this handler's reply; the other threads are suspended here so
// the dump is consistent, and resumed before the reply.
int dump(const Args& a, task_t task, thread_t crashing, std::int32_t exception, std::int64_t code0, std::int64_t code1, std::int64_t stamp) {
    task_suspend(task);
    ch::DumpContents d;
    d.platform = ch::kPlatformMac;
#if defined(__aarch64__) || defined(__arm64__)
    d.cpu = ch::kCpuArm64;
#else
    d.cpu = ch::kCpuAmd64;
#endif
    d.time_stamp = static_cast<std::uint32_t>(stamp);
    char version[64] = {0};
    std::size_t len = sizeof version - 1;
    if (sysctlbyname("kern.osproductversion", version, &len, nullptr, 0) == 0) {
        d.os_version = std::string("macOS ") + version;
        std::sscanf(version, "%u.%u.%u", &d.os_major, &d.os_minor, &d.os_build);
    }
    d.processors = static_cast<std::uint8_t>(std::clamp<long>(sysconf(_SC_NPROCESSORS_ONLN), 1, 255));
    d.crashing_thread = thread_id(crashing);
    d.exception_code = static_cast<std::uint32_t>(exception); // EXC_BAD_ACCESS and so on, as Breakpad writes for macOS
    d.exception_flags = static_cast<std::uint32_t>(code0);    // KERN_INVALID_ADDRESS and so on
    d.exception_address = static_cast<std::uint64_t>(code1);  // the fault address for EXC_BAD_ACCESS
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(task, &threads, &count) == KERN_SUCCESS) {
        for (mach_msg_type_number_t i = 0; i < count; ++i) {
            ch::ThreadRecord t;
            t.id = thread_id(threads[i]);
            std::uint64_t sp = 0, pc = 0;
            if (thread_context(threads[i], t.context, sp, pc)) {
                const std::uint64_t from = sp >= 128 ? sp - 128 : sp;
                t.stack_start = from;
                t.stack = read_memory(task, from, 256 * 1024);
                if (t.id == d.crashing_thread) {
                    d.exception_context = t.context;
                    const std::uint64_t near = pc >= 256 ? pc - 256 : 0;
                    d.memory.push_back({near, read_memory(task, near, 512)});
                }
            }
            d.threads.push_back(std::move(t));
            mach_port_deallocate(mach_task_self(), threads[i]);
        }
        mach_vm_deallocate(mach_task_self(), reinterpret_cast<mach_vm_address_t>(threads), count * sizeof(thread_act_t));
    }
    d.modules = modules(task);
    task_resume(task);
    const fs::path out = dir_path(a) / dump_name(a, stamp);
    if (!write_file(out, ch::write_minidump(d))) return 2;
    prune(a);
    std::fprintf(stderr, "gamut_crash_handler: minidump written to %s\n", out.string().c_str());
    return 0;
}

#pragma pack(push, 4)
// mach_exception_raise (EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES), message id 2405.
struct ExceptionRequest {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t thread;
    mach_msg_port_descriptor_t task;
    NDR_record_t ndr;
    exception_type_t exception;
    mach_msg_type_number_t code_count;
    std::int64_t code[2];
    mach_msg_trailer_t trailer;
};
struct ExceptionReply {
    mach_msg_header_t head;
    NDR_record_t ndr;
    kern_return_t result;
};
#pragma pack(pop)

int serve(const Args& a) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    mach_port_t port = MACH_PORT_NULL;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (bootstrap_check_in(bootstrap_port, a.service.c_str(), &port) != KERN_SUCCESS) return 1;
#pragma clang diagnostic pop
    const char ready = static_cast<char>(proto::kReady);
    if (send(a.fd, &ready, 1, 0) != 1) return 1;
    // The game closes its end when its session ends: exit then.
    std::thread([fd = a.fd] {
        char c;
        while (recv(fd, &c, 1, 0) > 0) {
        }
        _exit(0);
    }).detach();
    for (;;) {
        ExceptionRequest req{};
        if (mach_msg(&req.head, MACH_RCV_MSG, 0, sizeof req, port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) != MACH_MSG_SUCCESS) continue;
        if (req.head.msgh_id != 2405) {
            mach_msg_destroy(&req.head);
            continue;
        }
        const std::int64_t stamp = static_cast<std::int64_t>(std::time(nullptr));
        proto::Reply reply;
        reply.unix_time = stamp;
        reply.status = dump(a, req.task.name, req.thread.name, req.exception, req.code_count > 0 ? req.code[0] : 0,
                            req.code_count > 1 ? req.code[1] : 0, stamp);
        send(a.fd, &reply, sizeof reply, 0); // before the kernel reply, so the game's signal handler finds it
        mach_port_deallocate(mach_task_self(), req.thread.name);
        mach_port_deallocate(mach_task_self(), req.task.name);
        // KERN_FAILURE: not handled, so the kernel raises the signal and the game writes its text report.
        ExceptionReply out{};
        out.head.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(req.head.msgh_bits), 0);
        out.head.msgh_remote_port = req.head.msgh_remote_port;
        out.head.msgh_local_port = MACH_PORT_NULL;
        out.head.msgh_size = sizeof out;
        out.head.msgh_id = req.head.msgh_id + 100;
        out.ndr = NDR_record;
        out.result = KERN_FAILURE;
        mach_msg(&out.head, MACH_SEND_MSG, sizeof out, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
    }
}

#else

int serve(const Args&) {
    std::fprintf(stderr, "gamut_crash_handler: not supported on this platform yet\n");
    return 1;
}

#endif

} // namespace

int main(int argc, char** argv) {
    Args a;
#if defined(_WIN32)
    // UTF-8 arguments from the wide command line, so crash folders with any characters work.
    std::vector<std::string> utf8;
    std::vector<char*> wargv;
    int wargc = 0;
    if (LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &wargc)) {
        for (int i = 0; i < wargc; ++i) {
            const int n = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, nullptr, 0, nullptr, nullptr);
            std::string s(static_cast<std::size_t>(n > 0 ? n - 1 : 0), '\0');
            if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w[i], -1, s.data(), n, nullptr, nullptr);
            utf8.push_back(std::move(s));
        }
        LocalFree(w);
        for (std::string& s : utf8) wargv.push_back(s.data());
        argc = static_cast<int>(wargv.size());
        argv = wargv.data();
    }
#endif
    if (!parse(argc, argv, a)) {
        std::fprintf(stderr, "usage: gamut_crash_handler --fd N --pid P --dir DIR --app NAME [--keep K]\n");
        return 64;
    }
    return serve(a);
}
