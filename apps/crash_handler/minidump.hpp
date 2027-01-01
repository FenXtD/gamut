// SPDX-License-Identifier: Apache-2.0
// A small writer for the minidump file format (ADR-2620): the subset that debuggers, Breakpad's
// minidump_stackwalk, rust-minidump and tools/crash/minidump.py read. Streams: system info,
// thread list (context and stack memory per thread), module list (with a CodeView record holding
// the GNU build id as Breakpad's 'BpEL' record), exception, memory list and, on Linux, the
// process maps as text. Layouts follow Microsoft's minidumpapiset.h and Breakpad's
// minidump_format.h; every structure is written field by field in little-endian order.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::crashhandler {

enum : std::uint32_t {
    kThreadListStream = 3,
    kModuleListStream = 4,
    kMemoryListStream = 5,
    kExceptionStream = 6,
    kSystemInfoStream = 7,
    kLinuxCpuInfo = 0x47670003,
    kLinuxProcStatus = 0x47670004,
    kLinuxCmdLine = 0x47670006,
    kLinuxMaps = 0x47670009,
};

enum : std::uint16_t { kCpuAmd64 = 9, kCpuArm64 = 12 };
enum : std::uint32_t { kPlatformWindowsNt = 2, kPlatformMac = 0x8101, kPlatformLinux = 0x8201 };

// Little-endian byte buffer with the minidump's relative virtual addresses (RVAs: file offsets).
class Blob {
public:
    std::vector<std::uint8_t> bytes;
    [[nodiscard]] std::uint32_t rva() const { return static_cast<std::uint32_t>(bytes.size()); }
    void u8(std::uint8_t v) { bytes.push_back(v); }
    void u16(std::uint16_t v) { put(&v, 2); }
    void u32(std::uint32_t v) { put(&v, 4); }
    void u64(std::uint64_t v) { put(&v, 8); }
    void put(const void* p, std::size_t n) {
        const auto* b = static_cast<const std::uint8_t*>(p);
        bytes.insert(bytes.end(), b, b + n);
    }
    void zeros(std::size_t n) { bytes.insert(bytes.end(), n, 0); }
    void align(std::size_t a) {
        while (bytes.size() % a) bytes.push_back(0);
    }
    void patch32(std::uint32_t at, std::uint32_t v) { std::memcpy(bytes.data() + at, &v, 4); }
    // MINIDUMP_STRING: byte length, UTF-16LE characters, a 16-bit terminator. Returns its RVA.
    std::uint32_t string(std::string_view s) {
        align(4);
        const std::uint32_t at = rva();
        std::u16string w;
        for (std::size_t i = 0; i < s.size();) { // UTF-8 to UTF-16
            std::uint32_t c = static_cast<std::uint8_t>(s[i]);
            std::size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            if (i + n > s.size()) n = 1;
            if (n > 1) {
                c &= (0x7Fu >> n);
                for (std::size_t k = 1; k < n; ++k) c = (c << 6) | (static_cast<std::uint8_t>(s[i + k]) & 0x3Fu);
            }
            i += n;
            if (c >= 0x10000) {
                c -= 0x10000;
                w.push_back(static_cast<char16_t>(0xD800 + (c >> 10)));
                w.push_back(static_cast<char16_t>(0xDC00 + (c & 0x3FF)));
            } else {
                w.push_back(static_cast<char16_t>(c));
            }
        }
        u32(static_cast<std::uint32_t>(w.size() * 2));
        for (const char16_t ch : w) u16(static_cast<std::uint16_t>(ch));
        u16(0);
        return at;
    }
};

struct Location {
    std::uint32_t size{0}, rva{0};
};

struct ThreadRecord {
    std::uint32_t id{0};
    std::uint64_t stack_start{0};
    std::vector<std::uint8_t> stack;
    std::vector<std::uint8_t> context; // CONTEXT_AMD64 (1232 bytes) or Breakpad's CONTEXT_ARM64 (912 bytes)
};

struct ModuleRecord {
    std::uint64_t base{0};
    std::uint32_t size{0};
    std::string name;
    std::vector<std::uint8_t> build_id; // GNU build id (Linux) or LC_UUID (macOS); empty: none
    bool pe_pdb{false};                 // Windows modules are described by MiniDumpWriteDump instead
};

struct MemoryRecord {
    std::uint64_t start{0};
    std::vector<std::uint8_t> bytes;
};

struct DumpContents {
    std::uint16_t cpu{kCpuAmd64};
    std::uint32_t platform{kPlatformLinux};
    std::uint8_t processors{1};
    std::uint32_t os_major{0}, os_minor{0}, os_build{0};
    std::string os_version; // free text (uname release and version)
    std::vector<ThreadRecord> threads;
    std::vector<ModuleRecord> modules;
    std::vector<MemoryRecord> memory; // extra ranges (around the faulting instruction)
    std::uint32_t crashing_thread{0};
    std::uint32_t exception_code{0};  // signal number (POSIX) or exception code
    std::uint32_t exception_flags{0}; // si_code
    std::uint64_t exception_address{0};
    std::vector<std::uint8_t> exception_context; // the crashing thread's context at the fault
    std::string maps, cmdline, status;          // Linux text streams (empty: left out)
    std::uint32_t time_stamp{0};
};

// Serialises `d` into a complete minidump file.
inline std::vector<std::uint8_t> write_minidump(const DumpContents& d) {
    Blob b;
    struct Dir {
        std::uint32_t type;
        Location loc;
    };
    std::vector<Dir> dirs;
    // Header (32 bytes), patched at the end.
    b.u32(0x504d444du); // "MDMP"
    b.u32(0x0000a793u);
    b.u32(0);           // number of streams
    b.u32(0);           // directory RVA
    b.u32(0);           // checksum
    b.u32(d.time_stamp);
    b.u64(0);           // flags
    const auto blob = [&](const std::vector<std::uint8_t>& bytes, std::size_t align = 16) {
        b.align(align);
        Location l{static_cast<std::uint32_t>(bytes.size()), b.rva()};
        b.put(bytes.data(), bytes.size());
        return l;
    };

    // Thread data first, so the stream records can point at it.
    std::vector<Location> stacks, contexts;
    for (const ThreadRecord& t : d.threads) {
        stacks.push_back(blob(t.stack));
        contexts.push_back(blob(t.context));
    }
    const Location exception_context = blob(d.exception_context.empty() ? std::vector<std::uint8_t>{} : d.exception_context);
    std::vector<Location> extra;
    for (const MemoryRecord& m : d.memory) extra.push_back(blob(m.bytes));
    std::vector<std::uint32_t> names, cvs;
    std::vector<std::uint32_t> cv_sizes;
    for (const ModuleRecord& m : d.modules) {
        names.push_back(b.string(m.name));
        b.align(4);
        cvs.push_back(b.rva());
        if (m.build_id.empty()) {
            cv_sizes.push_back(0);
            continue;
        }
        if (d.platform == kPlatformMac) { // 'RSDS' record: the UUID as the GUID, age 0, the module name
            b.u32(0x53445352u);
            b.put(m.build_id.data(), std::min<std::size_t>(m.build_id.size(), 16));
            if (m.build_id.size() < 16) b.zeros(16 - m.build_id.size());
            b.u32(0);
            b.put(m.name.data(), m.name.size());
            b.u8(0);
            cv_sizes.push_back(b.rva() - cvs.back());
        } else { // Breakpad's ELF record: 'BpEL' and the build id bytes
            b.u32(0x4270454cu);
            b.put(m.build_id.data(), m.build_id.size());
            cv_sizes.push_back(b.rva() - cvs.back());
        }
    }
    const std::uint32_t csd = b.string(d.os_version);

    // Streams.
    b.align(4);
    {
        const std::uint32_t at = b.rva();
        b.u32(static_cast<std::uint32_t>(d.threads.size()));
        for (std::size_t i = 0; i < d.threads.size(); ++i) {
            const ThreadRecord& t = d.threads[i];
            b.u32(t.id);
            b.u32(0); // suspend count
            b.u32(0); // priority class
            b.u32(0); // priority
            b.u64(0); // TEB
            b.u64(t.stack_start);
            b.u32(stacks[i].size);
            b.u32(stacks[i].rva);
            b.u32(contexts[i].size);
            b.u32(contexts[i].rva);
        }
        dirs.push_back({kThreadListStream, {b.rva() - at, at}});
    }
    {
        b.align(4);
        const std::uint32_t at = b.rva();
        b.u32(static_cast<std::uint32_t>(d.modules.size()));
        for (std::size_t i = 0; i < d.modules.size(); ++i) {
            const ModuleRecord& m = d.modules[i];
            b.u64(m.base);
            b.u32(m.size);
            b.u32(0); // checksum
            b.u32(0); // time stamp
            b.u32(names[i]);
            b.u32(0xFEEF04BDu); // VS_FIXEDFILEINFO signature, then 12 zero fields
            b.zeros(12 * 4);
            b.u32(cv_sizes[i]);
            b.u32(cv_sizes[i] ? cvs[i] : 0);
            b.u32(0); // misc record
            b.u32(0);
            b.u64(0);
            b.u64(0);
        }
        dirs.push_back({kModuleListStream, {b.rva() - at, at}});
    }
    {
        b.align(4);
        const std::uint32_t at = b.rva();
        b.u32(static_cast<std::uint32_t>(d.threads.size() + d.memory.size()));
        for (std::size_t i = 0; i < d.threads.size(); ++i) {
            b.u64(d.threads[i].stack_start);
            b.u32(stacks[i].size);
            b.u32(stacks[i].rva);
        }
        for (std::size_t i = 0; i < d.memory.size(); ++i) {
            b.u64(d.memory[i].start);
            b.u32(extra[i].size);
            b.u32(extra[i].rva);
        }
        dirs.push_back({kMemoryListStream, {b.rva() - at, at}});
    }
    {
        b.align(4);
        const std::uint32_t at = b.rva();
        b.u32(d.crashing_thread);
        b.u32(0);
        b.u32(d.exception_code);
        b.u32(d.exception_flags);
        b.u64(0); // nested record
        b.u64(d.exception_address);
        b.u32(1); // parameters: the fault address
        b.u32(0);
        b.u64(d.exception_address);
        b.zeros(14 * 8);
        b.u32(exception_context.size);
        b.u32(exception_context.rva);
        dirs.push_back({kExceptionStream, {b.rva() - at, at}});
    }
    {
        b.align(4);
        const std::uint32_t at = b.rva();
        b.u16(d.cpu);
        b.u16(0); // level
        b.u16(0); // revision
        b.u8(d.processors);
        b.u8(1);  // product type: workstation
        b.u32(d.os_major);
        b.u32(d.os_minor);
        b.u32(d.os_build);
        b.u32(d.platform);
        b.u32(csd);
        b.u16(0);
        b.u16(0);
        b.zeros(24); // CPU information
        dirs.push_back({kSystemInfoStream, {b.rva() - at, at}});
    }
    const auto text = [&](std::uint32_t type, const std::string& s) {
        if (s.empty()) return;
        const std::vector<std::uint8_t> bytes(s.begin(), s.end());
        dirs.push_back({type, blob(bytes, 4)});
    };
    text(kLinuxMaps, d.maps);
    text(kLinuxCmdLine, d.cmdline);
    text(kLinuxProcStatus, d.status);

    b.align(4);
    const std::uint32_t dir_rva = b.rva();
    for (const Dir& e : dirs) {
        b.u32(e.type);
        b.u32(e.loc.size);
        b.u32(e.loc.rva);
    }
    b.patch32(8, static_cast<std::uint32_t>(dirs.size()));
    b.patch32(12, dir_rva);
    return std::move(b.bytes);
}

} // namespace gamut::crashhandler
