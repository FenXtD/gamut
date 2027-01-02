// SPDX-License-Identifier: Apache-2.0
// Trusted pack key embedded in the player executable and the export's code signing and
// notarisation hooks (ADR-2622).
#include "gamut/player/export.hpp"

#include "gamut/core/process.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>

namespace gamut::player {
namespace {

constexpr std::size_t kMarkerBytes = 16;
constexpr std::size_t kKeyOffset = kMarkerBytes;

// The slot an export fills in. It is initialised (so it sits in the data section, present in the
// file), volatile (so reads are not folded into the blank value at compile time) and referenced
// by embedded_pack_key() (so the linker keeps it). Its marker is written out character by
// character here and nowhere else in the player: the exporter builds its search pattern at run
// time, from the reversed bytes below, so the player holds exactly one copy per architecture.
#if defined(__GNUC__)
[[gnu::used]]
#endif
alignas(16) volatile unsigned char g_key_slot[kEmbeddedKeySlotBytes] = {
    'G', 'a', 'm', 'u', 't', 'P', 'a', 'c', 'k', 'K', 'e', 'y', 'S', 'l', 'o', 't',
};

// Volatile, so the optimiser cannot fold the reversal back into a "GamutPackKeySlot" constant in
// read-only data (GCC 15 at -O2 does, which gave the player a second match).
volatile const char kReversedMarker[kMarkerBytes] = {'t', 'o', 'l', 'S', 'y', 'e', 'K', 'k',
                                                     'c', 'a', 'P', 't', 'u', 'm', 'a', 'G'};

std::string quote_argument(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\"'\\") == std::string::npos) return a;
    std::string q = "\"";
    for (char c : a) {
        if (c == '"' || c == '\\') q += '\\';
        q += c;
    }
    return q + '"';
}

} // namespace

std::string embedded_key_marker() {
    std::string m(kMarkerBytes, '\0');
    for (std::size_t i = 0; i < kMarkerBytes; ++i) m[i] = kReversedMarker[kMarkerBytes - 1 - i];
    return m;
}

std::optional<pack::PublicKey> embedded_pack_key() noexcept {
    pack::PublicKey key{};
    bool any = false;
    for (std::size_t i = 0; i < key.size(); ++i) {
        key[i] = g_key_slot[kKeyOffset + i];
        any = any || key[i] != 0;
    }
    if (!any) return std::nullopt;
    return key;
}

void set_embedded_pack_key_for_tests(const std::optional<pack::PublicKey>& key) noexcept {
    for (std::size_t i = 0; i < 32; ++i) g_key_slot[kKeyOffset + i] = key ? (*key)[i] : 0;
}

Result<std::size_t> embed_pack_key(const fs::Path& executable, const pack::PublicKey& key) {
    std::fstream f(executable, std::ios::in | std::ios::out | std::ios::binary);
    if (!f) return make_error(ErrorCode::IoError, std::format("cannot open {} to embed the pack key", executable.string()));
    const std::string bytes{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    const std::string marker = embedded_key_marker();
    std::vector<std::size_t> slots;
    for (std::size_t at = bytes.find(marker); at != std::string::npos; at = bytes.find(marker, at + 1))
        if (at + kEmbeddedKeySlotBytes <= bytes.size()) slots.push_back(at); // one per slice of a universal binary
    if (slots.empty())
        return make_error(ErrorCode::NotFound, std::format("{} has no pack key slot (a player built before ADR-2622, or not a Gamut player)",
                                                           executable.string()));
    f.clear();
    for (std::size_t at : slots) {
        f.seekp(static_cast<std::streamoff>(at + kKeyOffset));
        f.write(reinterpret_cast<const char*>(key.data()), static_cast<std::streamsize>(key.size()));
    }
    f.flush();
    if (!f) return make_error(ErrorCode::IoError, std::format("cannot write the pack key into {}", executable.string()));
    return slots.size();
}

Result<std::vector<std::string>> split_command_line(std::string_view line) {
    std::vector<std::string> out;
    std::string cur;
    bool in_arg = false;
    char quote = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quote) {
            if (c == quote) quote = 0;
            else if (c == '\\' && quote == '"' && i + 1 < line.size() && (line[i + 1] == '"' || line[i + 1] == '\\')) cur += line[++i];
            else cur += c;
        } else if (c == '"' || c == '\'') {
            quote = c;
            in_arg = true;
        } else if (c == ' ' || c == '\t') {
            if (in_arg) out.push_back(std::move(cur)), cur.clear(), in_arg = false;
        } else {
            cur += c;
            in_arg = true;
        }
    }
    if (quote) return make_error(ErrorCode::InvalidArgument, std::format("unterminated {} quote in: {}", quote, line));
    if (in_arg) out.push_back(std::move(cur));
    return out;
}

std::vector<std::string> expand_hook(std::span<const std::string> command, const HookPaths& paths) {
    std::vector<std::string> out;
    out.reserve(command.size());
    for (std::string a : command) {
        for (const auto& [name, value] : {std::pair<std::string_view, const fs::Path*>{"{path}", &paths.path},
                                          {"{executable}", &paths.executable},
                                          {"{output}", &paths.output}}) {
            const std::string v = value->string();
            for (std::size_t at = a.find(name); at != std::string::npos; at = a.find(name, at + v.size())) a.replace(at, name.size(), v);
        }
        out.push_back(std::move(a));
    }
    return out;
}

std::string format_command(std::span<const std::string> args) {
    std::string s;
    for (const auto& a : args) {
        if (!s.empty()) s += ' ';
        s += quote_argument(a);
    }
    return s;
}

Status run_export_hook(std::string_view label, std::span<const std::string> args, const fs::Path& working_directory) {
    if (args.empty()) return {};
    process::LaunchOptions lo;
    lo.args.assign(args.begin(), args.end());
    lo.working_directory = working_directory.string();
    lo.stderr_to_stdout = true;
    lo.max_line_bytes = 16u << 20;
    auto child = process::ChildProcess::spawn(lo);
    if (!child) return make_error(ErrorCode::NotFound, std::format("{} command: {}", label, child.error().message));
    (*child)->close_stdin();
    auto output = (*child)->read_to_end(-1);
    const std::optional<int> code = (*child)->wait(-1);
    std::string text = output && *output ? **output : std::string();
    if (text.size() > 4000) text = "..." + text.substr(text.size() - 4000);
    if (!code || *code != 0)
        return make_error(ErrorCode::IoError, std::format("{} command failed (exit code {}): {}\n{}", label, code ? *code : -1,
                                                          format_command(args), text));
    return {};
}

} // namespace gamut::player
