// SPDX-License-Identifier: Apache-2.0
#include "gamut/core/text_search.hpp"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <regex>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif !defined(__EMSCRIPTEN__)
#include <pthread.h>
#define GAMUT_TEXT_SEARCH_PTHREAD 1
#endif

namespace gamut::text_search {

namespace {

constexpr std::size_t kContext = 400; // bytes of a long line kept around a match
constexpr std::size_t kSniff = 8192;  // bytes checked for NUL to tell binary files
// std::regex matches recursively, one stack frame chain per character consumed (ADR-1431):
// "(a|b)*c" needs about 400 bytes of stack per character of the line in a debug build and
// nested groups more. Regular expressions therefore run on a thread with a large stack and
// skip lines longer than this, reporting them, instead of overflowing the stack.
constexpr std::size_t kMaxRegexLine = 16 * 1024;
constexpr std::size_t kRegexStack = 128u << 20;

// Runs fn() on a thread with a kRegexStack stack and returns its result; runs it in place
// when no such thread can be started.
template <typename Fn> auto on_deep_stack(Fn&& fn) -> decltype(fn()) {
    using R = decltype(fn());
    struct Job {
        Fn* fn;
        std::optional<R> result;
        std::exception_ptr error;
        void run() {
            try {
                result.emplace((*fn)());
            } catch (...) {
                error = std::current_exception();
            }
        }
    } job{&fn, std::nullopt, nullptr};
    bool ran = false;
#if defined(_WIN32)
    auto entry = [](LPVOID p) -> DWORD {
        static_cast<Job*>(p)->run();
        return 0;
    };
    if (HANDLE h = CreateThread(nullptr, kRegexStack, entry, &job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)) {
        WaitForSingleObject(h, INFINITE);
        CloseHandle(h);
        ran = true;
    }
#elif defined(GAMUT_TEXT_SEARCH_PTHREAD)
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) == 0) {
        pthread_t t;
        auto entry = [](void* p) -> void* {
            static_cast<Job*>(p)->run();
            return nullptr;
        };
        if (pthread_attr_setstacksize(&attr, kRegexStack) == 0 && pthread_create(&t, &attr, entry, &job) == 0) {
            pthread_join(t, nullptr);
            ran = true;
        }
        pthread_attr_destroy(&attr);
    }
#endif
    if (!ran) job.run();
    if (job.error) std::rethrow_exception(job.error);
    return std::move(*job.result);
}

thread_local bool t_deep = false; // this thread already runs on_deep_stack

// Marks the thread as deep for the call it wraps.
struct DeepScope {
    DeepScope() noexcept { t_deep = true; }
    ~DeepScope() { t_deep = false; }
    DeepScope(const DeepScope&) = delete;
    DeepScope& operator=(const DeepScope&) = delete;
};

bool word_char(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return (u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_' || u >= 0x80;
}

char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

// Decodes one UTF-8 code point at `pos` (advancing it); a malformed byte decodes as itself so
// any byte string still matches byte for byte.
char32_t decode(std::string_view s, std::size_t& pos) noexcept {
    const auto b0 = static_cast<unsigned char>(s[pos]);
    const auto cont = [&](std::size_t i) { return i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80; };
    std::size_t n = b0 >= 0xF0 && b0 < 0xF8 ? 4 : b0 >= 0xE0 ? 3 : b0 >= 0xC2 && b0 < 0xE0 ? 2 : 1;
    if (b0 >= 0xF8) n = 1;
    for (std::size_t i = 1; i < n; ++i)
        if (!cont(pos + i)) n = 1;
    if (n == 1) {
        ++pos;
        return b0 < 0x80 ? char32_t(b0) : char32_t(0xDC00 + b0); // lone surrogate range: never a real letter
    }
    char32_t cp = b0 & (0xFF >> (n + 1));
    for (std::size_t i = 1; i < n; ++i) cp = (cp << 6) | (static_cast<unsigned char>(s[pos + i]) & 0x3F);
    pos += n;
    return cp;
}

// The irregular simple foldings of Latin Extended-B (Ɓ, Ə, the Vietnamese Ơ and Ư...), Greek
// (archaic letters, Ϲ, ϐ, ϑ, ϕ...) and two Georgian capitals, from CaseFolding.txt (Unicode 16),
// which the regular runs in fold() miss (ADR-1401). Sorted by the first code point.
constexpr std::pair<char32_t, char32_t> kIrregularFolds[] = {
    {0x181, 0x253}, {0x182, 0x183}, {0x184, 0x185}, {0x186, 0x254}, {0x187, 0x188}, {0x189, 0x256},
    {0x18A, 0x257}, {0x18B, 0x18C}, {0x18E, 0x1DD}, {0x18F, 0x259}, {0x190, 0x25B}, {0x191, 0x192},
    {0x193, 0x260}, {0x194, 0x263}, {0x196, 0x269}, {0x197, 0x268}, {0x198, 0x199}, {0x19C, 0x26F},
    {0x19D, 0x272}, {0x19F, 0x275}, {0x1A0, 0x1A1}, {0x1A2, 0x1A3}, {0x1A4, 0x1A5}, {0x1A6, 0x280},
    {0x1A7, 0x1A8}, {0x1A9, 0x283}, {0x1AC, 0x1AD}, {0x1AE, 0x288}, {0x1AF, 0x1B0}, {0x1B1, 0x28A},
    {0x1B2, 0x28B}, {0x1B3, 0x1B4}, {0x1B5, 0x1B6}, {0x1B7, 0x292}, {0x1B8, 0x1B9}, {0x1BC, 0x1BD},
    {0x1F6, 0x195}, {0x1F7, 0x1BF}, {0x220, 0x19E}, {0x23A, 0x2C65}, {0x23B, 0x23C}, {0x23D, 0x19A},
    {0x23E, 0x2C66}, {0x241, 0x242}, {0x243, 0x180}, {0x244, 0x289}, {0x245, 0x28C}, {0x246, 0x247},
    {0x248, 0x249}, {0x24A, 0x24B}, {0x24C, 0x24D}, {0x24E, 0x24F}, {0x370, 0x371}, {0x372, 0x373},
    {0x376, 0x377}, {0x37F, 0x3F3}, {0x3CF, 0x3D7}, {0x3D0, 0x3B2}, {0x3D1, 0x3B8}, {0x3D5, 0x3C6},
    {0x3D6, 0x3C0}, {0x3D8, 0x3D9}, {0x3DA, 0x3DB}, {0x3DC, 0x3DD}, {0x3DE, 0x3DF}, {0x3E0, 0x3E1},
    {0x3E2, 0x3E3}, {0x3E4, 0x3E5}, {0x3E6, 0x3E7}, {0x3E8, 0x3E9}, {0x3EA, 0x3EB}, {0x3EC, 0x3ED},
    {0x3EE, 0x3EF}, {0x3F0, 0x3BA}, {0x3F1, 0x3C1}, {0x3F4, 0x3B8}, {0x3F5, 0x3B5}, {0x3F7, 0x3F8},
    {0x3F9, 0x3F2}, {0x3FA, 0x3FB}, {0x3FD, 0x37B}, {0x3FE, 0x37C}, {0x3FF, 0x37D}, {0x10C7, 0x2D27},
    {0x10CD, 0x2D2D},
};

// Simple case folding (ADR-1201) for ASCII, Latin-1, Latin Extended-A, Greek and Cyrillic, and
// since ADR-1374 also Latin Extended-B (the regular pairs), Latin Extended Additional (Vietnamese
// and other precomposed letters), Cyrillic Supplement and the historic Cyrillic pairs, Armenian,
// Georgian Mtavruli and fullwidth Latin. Other letters compare exactly.
char32_t fold(char32_t c) noexcept {
    if (c < 0x80) return c >= 'A' && c <= 'Z' ? c + 32 : c;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32; // À-Þ (not ×)
    if (c == 0x178) return 0xFF;                            // Ÿ
    if (c == 0x17F) return 's';                             // ſ long s
    if (c == 0xB5) return 0x3BC;                            // µ micro sign: μ
    if (c >= 0x100 && c <= 0x17F) {
        if (c == 0x130 || c == 0x131 || c == 0x138 || c == 0x149) return c; // İ ı ĸ ŉ
        const bool odd_upper = (c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E);
        if (odd_upper) return (c & 1) ? c + 1 : c;
        return (c & 1) ? c : c + 1;
    }
    // Latin Extended-B: the runs of regular upper/lower pairs (Ǎ-ǜ, Ǟ-ǯ, Ǹ-ȳ) and the DŽ/LJ/NJ/DZ
    // triples (upper, title, lower).
    if (c >= 0x1CD && c <= 0x1DC) return (c & 1) ? c + 1 : c;
    if ((c >= 0x1DE && c <= 0x1EF) || (c >= 0x1F8 && c <= 0x21F) || (c >= 0x222 && c <= 0x233)) return (c & 1) ? c : c + 1;
    if (c == 0x1C4 || c == 0x1C5) return 0x1C6;
    if (c == 0x1C7 || c == 0x1C8) return 0x1C9;
    if (c == 0x1CA || c == 0x1CB) return 0x1CC;
    if (c == 0x1F1 || c == 0x1F2) return 0x1F3;
    if (c == 0x1F4) return 0x1F5;
    if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return c + 32; // Α-Ϋ
    if (c == 0x3C2) return 0x3C3;                              // final sigma
    if (c == 0x386) return 0x3AC;
    if (c >= 0x388 && c <= 0x38A) return c + 37;
    if (c == 0x38C) return 0x3CC;
    if (c == 0x38E || c == 0x38F) return c + 63;
    if (c >= 0x410 && c <= 0x42F) return c + 32; // А-Я
    if (c >= 0x400 && c <= 0x40F) return c + 80; // Ѐ-Џ
    // Cyrillic pairs (Ѡ-ҁ, Ҋ-ҿ, Ӑ-ԯ: upper even), Ӂ-ӎ (upper odd) and Ӏ (palochka).
    if ((c >= 0x460 && c <= 0x481) || (c >= 0x48A && c <= 0x4BF) || (c >= 0x4D0 && c <= 0x52F)) return (c & 1) ? c : c + 1;
    if (c >= 0x4C1 && c <= 0x4CE) return (c & 1) ? c + 1 : c;
    if (c == 0x4C0) return 0x4CF;
    if (c >= 0x531 && c <= 0x556) return c + 48;     // Armenian Ա-Ֆ
    if (c >= 0x1C90 && c <= 0x1CBF && c != 0x1CBB && c != 0x1CBC) return c - 0x1C90 + 0x10D0; // Georgian Mtavruli to Mkhedruli
    if (c >= 0x10A0 && c <= 0x10C5) return c - 0x10A0 + 0x2D00; // Georgian Asomtavruli to Nuskhuri
    if (c >= 0x1E00 && c <= 0x1E95) return (c & 1) ? c : c + 1; // Latin Extended Additional: Ḁ-ẕ
    if (c == 0x1E9B) return 0x1E61;                             // ẛ long s with dot above: ṡ
    if (c >= 0x1EA0 && c <= 0x1EFF) return (c & 1) ? c : c + 1; // Ạ-ỿ (Vietnamese)
    if (c >= 0xFF21 && c <= 0xFF3A) return c + 32;             // fullwidth Ａ-Ｚ
    const auto* it = std::lower_bound(std::begin(kIrregularFolds), std::end(kIrregularFolds), c,
                                      [](const std::pair<char32_t, char32_t>& e, char32_t x) { return e.first < x; });
    if (it != std::end(kIrregularFolds) && it->first == c) return it->second;
    return c;
}

// Full case folding (ADR-1374): the letters whose folded form is more than one letter, so that
// "STRASSE" finds "Straße" and a search for "fi" finds the "ﬁ" ligature. Writes up to three code
// points and returns how many; other letters fold one to one with fold().
std::size_t fold_full(char32_t c, char32_t out[3]) noexcept {
    auto put = [&](std::initializer_list<char32_t> cps) {
        std::size_t n = 0;
        for (const char32_t x : cps) out[n++] = x;
        return n;
    };
    switch (c) {
    case 0xDF: // ß
    case 0x1E9E: return put({'s', 's'}); // ẞ
    case 0xFB00: return put({'f', 'f'});
    case 0xFB01: return put({'f', 'i'});
    case 0xFB02: return put({'f', 'l'});
    case 0xFB03: return put({'f', 'f', 'i'});
    case 0xFB04: return put({'f', 'f', 'l'});
    case 0xFB05:
    case 0xFB06: return put({'s', 't'});
    case 0x587: return put({0x565, 0x582}); // Armenian ech-yiwn ligature
    default: out[0] = fold(c); return 1;
    }
}

// Folded code points of `text`, for a case-insensitive needle.
std::u32string folded(std::string_view text) {
    std::u32string out;
    char32_t buf[3];
    for (std::size_t i = 0; i < text.size();) {
        const std::size_t n = fold_full(decode(text, i), buf);
        out.append(buf, n);
    }
    return out;
}

// Bytes of `line` from `pos` that match the folded needle, or 0. A letter that folds to several
// (ß to ss) must match whole: a needle never ends or starts inside one.
std::size_t folded_match(std::string_view line, std::size_t pos, const std::u32string& needle) noexcept {
    std::size_t i = pos;
    std::size_t k = 0;
    char32_t buf[3];
    while (k < needle.size()) {
        if (i >= line.size()) return 0;
        const std::size_t n = fold_full(decode(line, i), buf);
        if (k + n > needle.size()) return 0;
        for (std::size_t j = 0; j < n; ++j)
            if (buf[j] != needle[k + j]) return 0;
        k += n;
    }
    return i - pos;
}

bool at_word_edges(std::string_view line, std::size_t pos, std::size_t len) noexcept {
    if (pos > 0 && word_char(line[pos - 1]) && word_char(line[pos])) return false;
    const std::size_t end = pos + len;
    return !(end < line.size() && len > 0 && word_char(line[end - 1]) && word_char(line[end]));
}

// A compiled query: a regular expression or a (possibly lowercased) needle.
struct Matcher {
    std::optional<std::regex> re;
    std::string needle;
    std::u32string folded_needle; // when !match_case (ADR-1201)
    bool match_case{false};
    bool whole_word{false};
    mutable std::size_t lines_skipped{0}; // regular expression: lines too long or too complex to match

    // Calls fn(pos, len, regex match or nullptr) for each match in `line`, left to right, not
    // overlapping. Stops when fn returns false.
    template <typename Fn> bool each(std::string_view line, Fn&& fn) const {
        if (re) {
            if (line.size() > kMaxRegexLine) {
                ++lines_skipped;
                return true;
            }
            // The matches are found before any is reported, so a line whose matching fails
            // (MSVC throws error_stack or error_complexity) reports none rather than some.
            std::vector<std::cmatch> found;
            try {
                std::cregex_iterator it(line.data(), line.data() + line.size(), *re), end;
                for (; it != end; ++it) found.push_back(*it);
            } catch (const std::regex_error&) {
                ++lines_skipped;
                return true;
            }
            for (const auto& m : found) {
                const auto pos = static_cast<std::size_t>(m.position(0));
                const auto len = static_cast<std::size_t>(m.length(0));
                if (len == 0) continue; // empty matches ("x*") would flood the results
                if (whole_word && !at_word_edges(line, pos, len)) continue;
                if (!fn(pos, len, &m)) return false;
            }
            return true;
        }
        if (!match_case) {
            for (std::size_t pos = 0; pos < line.size();) {
                const std::size_t n = folded_match(line, pos, folded_needle);
                if (n > 0 && (!whole_word || at_word_edges(line, pos, n))) {
                    if (!fn(pos, n, nullptr)) return false;
                    pos += n;
                } else {
                    decode(line, pos); // next character, not next byte
                }
            }
            return true;
        }
        const std::size_t n = needle.size();
        for (std::size_t pos = 0; pos + n <= line.size();) {
            bool hit = true;
            for (std::size_t i = 0; i < n && hit; ++i) hit = line[pos + i] == needle[i];
            if (hit && (!whole_word || at_word_edges(line, pos, n))) {
                if (!fn(pos, n, nullptr)) return false;
                pos += n;
            } else {
                ++pos;
            }
        }
        return true;
    }
};

Result<Matcher> compile(const Options& o) {
    if (o.query.empty()) return make_error(ErrorCode::InvalidArgument, "the search text is empty");
    if (o.query.find('\n') != std::string::npos) return make_error(ErrorCode::InvalidArgument, "the search text spans lines; search one line at a time");
    Matcher m;
    m.match_case = o.match_case;
    m.whole_word = o.whole_word;
    if (o.regex) {
        auto flags = std::regex::ECMAScript;
        if (!o.match_case) flags |= std::regex::icase;
        try {
            m.re.emplace(o.query, flags);
        } catch (const std::regex_error& e) {
            return make_error(ErrorCode::InvalidArgument, std::format("invalid regular expression: {}", e.what()));
        }
    } else {
        m.needle = o.query;
        if (!o.match_case) m.folded_needle = folded(o.query);
    }
    return m;
}

// Calls fn(line_number, line_offset, line) for each line, without its '\n' or "\r\n".
template <typename Fn> void each_line(std::string_view text, Fn&& fn) {
    std::uint32_t number = 1;
    for (std::size_t start = 0; start <= text.size(); ++number) {
        std::size_t end = text.find('\n', start);
        const bool last = end == std::string_view::npos;
        if (last) end = text.size();
        std::string_view line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (last && line.empty() && start == text.size() && number > 1) return; // trailing newline
        if (!fn(number, start, line)) return;
        if (last) return;
        start = end + 1;
    }
}

std::size_t utf8_back(std::string_view s, std::size_t i) noexcept {
    while (i > 0 && i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
    return i;
}

Match make_match(std::string_view file, std::uint32_t line_no, std::string_view line, std::size_t pos, std::size_t len) {
    Match m;
    m.file = std::string(file);
    m.line = line_no;
    m.column = static_cast<std::uint32_t>(pos + 1);
    m.length = static_cast<std::uint32_t>(len);
    if (line.size() <= kContext) {
        m.text = std::string(line);
        m.text_offset = static_cast<std::uint32_t>(pos);
    } else {
        const std::size_t from = utf8_back(line, pos > kContext / 4 ? pos - kContext / 4 : 0);
        const std::size_t to = utf8_back(line, std::min(line.size(), from + kContext));
        m.text = std::string(line.substr(from, std::max(to, std::min(line.size(), pos + len)) - from));
        m.text_offset = static_cast<std::uint32_t>(pos - from);
    }
    return m;
}

bool matches_include(const std::filesystem::path& p, const std::vector<std::string>& include) {
    if (include.empty()) return true;
    const std::string name = p.filename().string();
    std::string lname = name;
    for (char& c : lname) c = lower(c);
    for (std::string pat : include) {
        for (char& c : pat) c = lower(c);
        if (pat.starts_with("*")) pat.erase(0, 1);
        if (!pat.empty() && pat.front() != '.') pat.insert(pat.begin(), '.');
        if (pat.empty() || lname.ends_with(pat)) return true;
    }
    return false;
}

bool skipped_dir(const std::filesystem::path& rel) {
    const std::string name = rel.filename().string();
    if (name.starts_with(".")) return true;              // .gamut (derived data), .git, .vscode...
    return rel.has_parent_path() ? false : name == "build"; // the project's own build output
}

// The searchable files under root, sorted by relative path.
Result<std::vector<std::pair<std::string, std::filesystem::path>>> list_text_candidates(const fs::Path& root, const Options& o,
                                                                                         const std::atomic<bool>* cancel) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) return make_error(ErrorCode::NotFound, std::format("{} is not a folder", root.string()));
    std::vector<std::pair<std::string, std::filesystem::path>> files;
    std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot list {}: {}", root.string(), ec.message()));
    for (const std::filesystem::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec) break;
        if (cancel && cancel->load(std::memory_order_relaxed)) return make_error(ErrorCode::Cancelled, "search cancelled");
        const std::filesystem::path rel = it->path().lexically_relative(root);
        std::error_code tec;
        if (it->is_directory(tec)) {
            if (skipped_dir(rel) || it->is_symlink(tec)) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(tec)) continue;
        if (rel.filename().string().starts_with(".")) continue; // backups (.x.vbak1), temporaries, dotfiles
        if (!matches_include(rel, o.include)) continue;
        files.emplace_back(rel.generic_string(), it->path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

// The file's text, or nullopt when it is binary or too large.
Result<std::optional<std::string>> read_searchable(const std::filesystem::path& path, std::uint64_t max_bytes) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return make_error(ErrorCode::IoError, std::format("cannot read {}: {}", path.string(), ec.message()));
    if (size > max_bytes) return std::optional<std::string>{};
    auto text = fs::read_text(path, max_bytes);
    if (!text) return std::move(text).error();
    if (std::string_view(*text).substr(0, kSniff).find('\0') != std::string_view::npos) return std::optional<std::string>{};
    return std::optional<std::string>(std::move(*text));
}

// `text` with every match of `m` replaced; `count` receives the number of replacements.
std::string replace_with(const Matcher& m, std::string_view text, std::string_view replacement, std::size_t& count) {
    std::string out;
    out.reserve(text.size());
    std::size_t copied = 0;
    count = 0;
    each_line(text, [&](std::uint32_t, std::size_t offset, std::string_view line) {
        return m.each(line, [&](std::size_t pos, std::size_t len, const std::cmatch* rm) {
            out.append(text.substr(copied, offset + pos - copied));
            if (rm) out += rm->format(std::string(replacement));
            else out.append(replacement);
            copied = offset + pos + len;
            ++count;
            return true;
        });
    });
    out.append(text.substr(copied));
    return out;
}

} // namespace

Status validate(const Options& options) {
    auto m = compile(options);
    if (!m) return std::move(m).error();
    return {};
}

Result<std::vector<Match>> find_in_text(std::string_view text, const Options& options, std::string_view file) {
    if (options.regex && !t_deep) return on_deep_stack([&] {
        DeepScope deep;
        return find_in_text(text, options, file);
    });
    auto matcher = compile(options);
    if (!matcher) return std::move(matcher).error();
    std::vector<Match> out;
    each_line(text, [&](std::uint32_t n, std::size_t, std::string_view line) {
        return matcher->each(line, [&](std::size_t pos, std::size_t len, const std::cmatch*) {
            out.push_back(make_match(file, n, line, pos, len));
            return out.size() < options.max_matches;
        });
    });
    return out;
}

Result<Report> find_in_files(const fs::Path& root, const Options& options, const std::atomic<bool>* cancel) {
    if (options.regex && !t_deep) return on_deep_stack([&] {
        DeepScope deep;
        return find_in_files(root, options, cancel);
    });
    auto matcher = compile(options);
    if (!matcher) return std::move(matcher).error();
    auto files = list_text_candidates(root, options, cancel);
    if (!files) return std::move(files).error();
    Report report;
    for (const auto& [rel, path] : *files) {
        if (cancel && cancel->load(std::memory_order_relaxed)) return make_error(ErrorCode::Cancelled, "search cancelled");
        auto text = read_searchable(path, options.max_file_bytes);
        if (!text || !*text) {
            ++report.files_skipped;
            continue;
        }
        ++report.files_searched;
        const std::size_t before = report.matches.size();
        each_line(**text, [&](std::uint32_t n, std::size_t, std::string_view line) {
            return matcher->each(line, [&](std::size_t pos, std::size_t len, const std::cmatch*) {
                if (report.matches.size() >= options.max_matches) {
                    report.truncated = true;
                    return false;
                }
                report.matches.push_back(make_match(rel, n, line, pos, len));
                return true;
            });
        });
        if (report.matches.size() > before) ++report.files_matched;
        if (report.truncated) break;
    }
    report.lines_skipped = matcher->lines_skipped;
    return report;
}

Result<std::string> replace_in_text(std::string_view text, const Options& options, std::string_view replacement, std::size_t* count) {
    if (options.regex && !t_deep) return on_deep_stack([&] {
        DeepScope deep;
        return replace_in_text(text, options, replacement, count);
    });
    auto matcher = compile(options);
    if (!matcher) return std::move(matcher).error();
    std::size_t n = 0;
    std::string out = replace_with(*matcher, text, replacement, n);
    if (count) *count = n;
    return out;
}

Result<ReplaceReport> replace_in_files(const fs::Path& root, const Options& options, std::string_view replacement,
                                       const std::vector<std::string>& only) {
    if (options.regex && !t_deep) return on_deep_stack([&] {
        DeepScope deep;
        return replace_in_files(root, options, replacement, only);
    });
    auto matcher = compile(options);
    if (!matcher) return std::move(matcher).error();
    auto files = list_text_candidates(root, options, nullptr);
    if (!files) return std::move(files).error();
    ReplaceReport report;
    for (const auto& [rel, path] : *files) {
        if (!only.empty() && std::find(only.begin(), only.end(), rel) == only.end()) continue;
        auto text = read_searchable(path, options.max_file_bytes);
        if (!text || !*text) continue;
        std::size_t n = 0;
        const std::string replaced = replace_with(*matcher, **text, replacement, n);
        if (n == 0 || replaced == **text) continue;
        if (auto st = fs::write_text_atomic(path, replaced); !st) {
            report.errors.push_back(std::format("{}: {}", rel, st.error().message));
            continue;
        }
        report.files.push_back(rel);
        report.replacements += n;
    }
    report.lines_skipped = matcher->lines_skipped;
    return report;
}

} // namespace gamut::text_search
