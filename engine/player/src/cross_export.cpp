// SPDX-License-Identifier: Apache-2.0
// Cross-export (ADR-2623): which OS and CPU a player executable was built for, read from its
// file header, so an export for another desktop OS can be made on this one.
#include "gamut/player/export.hpp"

#include "gamut/core/build_info.hpp"

#include <array>
#include <format>
#include <fstream>

namespace gamut::player {
namespace {

std::uint32_t le16(const unsigned char* p) { return p[0] | (p[1] << 8); }
std::uint32_t le32(const unsigned char* p) { return le16(p) | (le16(p + 2) << 16); }
std::uint32_t be32(const unsigned char* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

std::string macho_arch(std::uint32_t cputype) {
    switch (cputype) {
    case 0x01000007u: return "x86_64";
    case 0x0100000Cu: return "arm64";
    default: return "other";
    }
}

} // namespace

Result<ExecutablePlatform> detect_executable_platform(const fs::Path& executable) {
    std::ifstream f(executable, std::ios::binary);
    if (!f) return make_error(ErrorCode::NotFound, std::format("cannot open {}", executable.string()));
    std::array<unsigned char, 64> h{};
    f.read(reinterpret_cast<char*>(h.data()), h.size());
    const auto got = static_cast<std::size_t>(f.gcount());
    const auto unknown = [&] {
        return make_error(ErrorCode::Unsupported,
                          std::format("{} is not a Windows, Linux or macOS executable (no PE, ELF or Mach-O header)", executable.string()));
    };
    if (got >= 20 && h[0] == 0x7f && h[1] == 'E' && h[2] == 'L' && h[3] == 'F') {
        const bool little = h[5] == 1;
        const std::uint32_t machine = little ? le16(h.data() + 18) : ((h[18] << 8) | h[19]);
        const std::string arch = machine == 0x3E ? "x86_64" : machine == 0xB7 ? "arm64" : "other";
        return ExecutablePlatform{"linux", arch};
    }
    if (got >= 0x40 && h[0] == 'M' && h[1] == 'Z') {
        const std::uint32_t pe = le32(h.data() + 0x3C);
        std::array<unsigned char, 6> sig{};
        f.clear();
        f.seekg(pe);
        f.read(reinterpret_cast<char*>(sig.data()), sig.size());
        if (f.gcount() != 6 || sig[0] != 'P' || sig[1] != 'E' || sig[2] != 0 || sig[3] != 0) return unknown();
        const std::uint32_t machine = le16(sig.data() + 4);
        const std::string arch = machine == 0x8664 ? "x86_64" : machine == 0xAA64 ? "arm64" : "other";
        return ExecutablePlatform{"windows", arch};
    }
    if (got >= 8 && le32(h.data()) == 0xFEEDFACFu) return ExecutablePlatform{"macos", macho_arch(le32(h.data() + 4))};
    // A universal binary: big-endian 0xCAFEBABE and a handful of slices (Java class files share
    // the magic but carry a version number in the same place, far above any slice count).
    if (got >= 8 && be32(h.data()) == 0xCAFEBABEu && be32(h.data() + 4) >= 1 && be32(h.data() + 4) <= 8) {
        const std::uint32_t slices = be32(h.data() + 4);
        if (slices == 1 && got >= 12) return ExecutablePlatform{"macos", macho_arch(be32(h.data() + 8))};
        return ExecutablePlatform{"macos", "universal"};
    }
    return unknown();
}

std::string resolve_export_platform(std::string_view platform) {
    if (platform.empty() || platform == "auto" || platform == "host") return build::platform();
    if (platform == "windows" || platform == "linux" || platform == "macos") return std::string(platform);
    return {};
}

} // namespace gamut::player
