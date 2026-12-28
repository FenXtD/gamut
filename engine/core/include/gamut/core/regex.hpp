// SPDX-License-Identifier: Apache-2.0
#pragma once
// A backtracking regular-expression engine for ECMAScript syntax that matches bytes with an
// explicit stack instead of recursion (ADR-1474). std::regex recurses once or more per
// character it consumes, so a long line overflows the thread's stack (ADR-1431); this engine
// uses heap memory that grows with the backtracking state and stops after a step budget, so a
// pathological pattern reports "gave up" instead of running for minutes.
//
// Syntax: alternation, groups (capturing, "(?:...)"), lookahead "(?=" "(?!", lookbehind "(?<="
// "(?<!", greedy and lazy quantifiers "* + ? {n} {n,} {n,m}", classes with ranges, negation,
// "[:alpha:]"-style names and escapes, "." (not a line break), "^" "$" (subject edges),
// "\b" "\B" (ASCII words), backreferences "\1".., "\d \w \s \D \W \S \t \n \r \v \f \0 \cX
// \xNN \uNNNN". Case-insensitive matching folds ASCII letters. Matching is on bytes, so a
// UTF-8 subject matches byte for byte; text_search rewrites code-point constructs to bytes.
#include "gamut/core/result.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::regex {

inline constexpr std::size_t npos = static_cast<std::size_t>(-1);

// Backtracking steps a search may take before it gives up: a few milliseconds of work, or 64
// steps per subject byte when that is more, so linear-time patterns finish on any subject.
inline constexpr std::size_t kDefaultStepLimit = std::size_t{1} << 22;
inline constexpr std::size_t kStepsPerByte = 64;
[[nodiscard]] inline std::size_t default_step_limit(std::size_t subject_size) noexcept {
    return subject_size > kDefaultStepLimit / kStepsPerByte ? subject_size * kStepsPerByte : kDefaultStepLimit;
}

// The groups of one match as byte offsets into the subject; group 0 is the whole match.
struct Captures {
    std::vector<std::size_t> slots; // begin, end per group; npos when the group took no part

    [[nodiscard]] std::size_t groups() const noexcept { return slots.size() / 2; }
    [[nodiscard]] bool matched(std::size_t g) const noexcept { return 2 * g + 1 < slots.size() && slots[2 * g] != npos; }
    [[nodiscard]] std::size_t position(std::size_t g = 0) const noexcept { return matched(g) ? slots[2 * g] : npos; }
    [[nodiscard]] std::size_t length(std::size_t g = 0) const noexcept { return matched(g) ? slots[2 * g + 1] - slots[2 * g] : 0; }
    [[nodiscard]] std::size_t end(std::size_t g = 0) const noexcept { return matched(g) ? slots[2 * g + 1] : npos; }
};

enum class Outcome { Match, NoMatch, GaveUp };

struct SearchOptions {
    std::size_t from{0};             // first byte a match may start at
    bool anchored{false};            // only a match starting exactly at `from`
    bool not_empty{false};           // reject empty matches
    std::size_t step_limit{0};       // 0: default_step_limit(subject.size())
    std::size_t* budget{nullptr};    // when set: steps left, shared across searches, used instead of step_limit
};

class Regex {
public:
    // A compiled pattern, or InvalidArgument naming what is wrong and where.
    [[nodiscard]] static Result<Regex> compile(std::string_view pattern, bool icase = false);

    // The leftmost match at or after options.from (ECMAScript picks the first alternative
    // that matches, not the longest). Lookbehind and \b see bytes before `from`.
    [[nodiscard]] Outcome search(std::string_view subject, Captures& out, const SearchOptions& options = {}) const;

    // Every non-overlapping match, left to right, the way std::regex_iterator walks: after an
    // empty match the next one must be non-empty at the same position or start one byte later.
    // Calls fn(const Captures&) and stops when it returns false. Returns GaveUp when a search
    // ran out of steps (the matches already reported stay reported), else Match or NoMatch.
    template <typename Fn> Outcome each(std::string_view subject, Fn&& fn, std::size_t step_limit = 0) const {
        Captures m;
        SearchOptions o;
        std::size_t budget = step_limit ? step_limit : default_step_limit(subject.size()); // one for the whole subject
        o.budget = &budget;
        bool any = false;
        for (;;) {
            Outcome r = search(subject, m, o);
            if (r == Outcome::NoMatch && o.anchored) { // no non-empty match at the empty one's place
                if (o.from >= subject.size()) break;
                ++o.from;
                o.anchored = o.not_empty = false;
                r = search(subject, m, o);
            }
            if (r == Outcome::GaveUp) return r;
            if (r == Outcome::NoMatch) break;
            any = true;
            if (!fn(static_cast<const Captures&>(m))) break;
            o.from = m.end();
            o.anchored = o.not_empty = m.length() == 0;
        }
        return any ? Outcome::Match : Outcome::NoMatch;
    }

    // The ECMAScript replacement: "$$" "$&" "$`" "$'" "$n" "$nn"; other text is copied.
    // "$`" is subject[prefix_from, match start), as std::match_results::format gives it.
    [[nodiscard]] std::string format(std::string_view replacement, std::string_view subject, const Captures& m,
                                     std::size_t prefix_from = 0) const;

    [[nodiscard]] std::size_t group_count() const noexcept; // capturing groups, not counting group 0

    struct Program;

private:
    explicit Regex(std::shared_ptr<const Program> p) : prog_(std::move(p)) {}
    std::shared_ptr<const Program> prog_;
};

} // namespace gamut::regex
