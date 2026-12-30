// SPDX-License-Identifier: Apache-2.0
// Project-wide find and replace in files (ADR-1144): plain or regular-expression search over the
// text files under a folder (scripts, scenes, prefabs, graphs, string tables, .meta files...),
// with per-line results for Studio's Find in Files panel and `gamut find`. Binary files (a NUL
// byte in the first 8 KiB), files over a size limit and derived folders (.gamut, build, .git and
// other dot folders) are skipped. Replacing rewrites only files that match, atomically.
#pragma once

#include "gamut/core/fs.hpp"
#include "gamut/core/result.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::text_search {

struct Options {
    std::string query;
    bool match_case{false};
    bool whole_word{false}; // the match starts and ends at a word boundary (letters, digits, _)
    bool regex{false};      // ECMAScript syntax with lookbehind (gamut::regex, ADR-1474), one line at a time
    // Regular expressions: also report and replace empty matches ("^" or "x*" before each
    // letter). Off for Find in Files, where they would flood the results; Studio's Batch Rename
    // turns it on so "^" prefixes a name (ADR-1479).
    bool empty_matches{false};
    // File name filters: "*.luau", "*.vscene" or a bare extension "luau"; empty searches every
    // text file.
    std::vector<std::string> include;
    std::uint64_t max_file_bytes{8ull << 20};
    std::size_t max_matches{10000};
};

struct Match {
    std::string file;         // relative to the searched folder, '/' separators
    std::uint32_t line{0};    // 1-based
    std::uint32_t column{0};  // 1-based, in bytes of the UTF-8 line
    // 1-based, in Unicode code points (characters) of the line, as text editors count columns
    // (ADR-1531); equal to `column` on ASCII lines. Invalid UTF-8 bytes count one each.
    std::uint32_t character{0};
    std::uint32_t length{0};  // bytes
    std::string text;         // the whole line (cut to 400 bytes around the match when longer)
    std::uint32_t text_offset{0}; // where the match starts in `text`
};

struct Report {
    std::vector<Match> matches;
    std::size_t files_searched{0};
    std::size_t files_matched{0};
    std::size_t files_skipped{0}; // binary or over max_file_bytes
    bool truncated{false};        // stopped at max_matches
    // Lines a regular expression gave up on: its backtracking ran out of steps (ADR-1474), as
    // "(a*)*b" does on a long run of a's. Lines of any length are matched; plain searches never skip.
    std::size_t lines_skipped{0};
};

// Checks the query (empty, or an invalid regular expression) without searching.
[[nodiscard]] Status validate(const Options& options);
// Matches in one text, `file` copied into each result.
[[nodiscard]] Result<std::vector<Match>> find_in_text(std::string_view text, const Options& options, std::string_view file = {});
// Every match under `root`, files in path order. Setting `*cancel` stops the walk (ErrorCode::Cancelled).
[[nodiscard]] Result<Report> find_in_files(const fs::Path& root, const Options& options, const std::atomic<bool>* cancel = nullptr);

// `text` with every match replaced. Regular expressions expand $1..$9, $& and $$ in
// `replacement`; plain searches insert it literally. `count` receives the number of replacements.
[[nodiscard]] Result<std::string> replace_in_text(std::string_view text, const Options& options, std::string_view replacement,
                                                  std::size_t* count = nullptr);

struct ReplaceReport {
    std::vector<std::string> files; // rewritten, relative like Match::file
    std::size_t replacements{0};
    std::vector<std::string> errors; // files that could not be written; the others are kept
    std::size_t lines_skipped{0};    // left unchanged, as in Report (ADR-1474)
};
// Replaces in every matching file under `root`; `only` (relative paths) limits it to those files.
[[nodiscard]] Result<ReplaceReport> replace_in_files(const fs::Path& root, const Options& options, std::string_view replacement,
                                                     const std::vector<std::string>& only = {});

} // namespace gamut::text_search
