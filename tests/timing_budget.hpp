// SPDX-License-Identifier: Apache-2.0
#pragma once
// Wall-clock performance budgets in tests (ADR-2677).
//
// A budget is asserted only in optimised builds without sanitizers: Debug and sanitizer builds
// run the same code 2 to 40 times slower, by a factor that depends on the compiler, the runner
// and the code, so each file used to guess its own scale and CI kept failing when a guess was
// wrong. There the measurement is reported instead (MESSAGE), so a Debug run still shows it.
//
//     GAMUT_CHECK_BUDGET(step_ms, 25.0);          // measured < budget in Release
//     GAMUT_CHECK_BUDGET(crowd_ms, animator_ms);  // relative budgets too
//
// This is for performance budgets only. A bound that proves something terminates at all (a
// script time budget stopping an endless loop, a cancelled job returning) is a behaviour check:
// keep it a plain CHECK with a margin far above every lane, and say so in a comment.

#include "doctest.h"

namespace gamut::test {

#if !defined(NDEBUG) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
inline constexpr bool kTimingBudgets = false;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
inline constexpr bool kTimingBudgets = false;
#else
inline constexpr bool kTimingBudgets = true;
#endif
#else
inline constexpr bool kTimingBudgets = true;
#endif

} // namespace gamut::test

#define GAMUT_CHECK_BUDGET(measured, budget)                                                                      \
    do {                                                                                                          \
        const double gamut_budget_measured_ = static_cast<double>(measured);                                     \
        const double gamut_budget_limit_ = static_cast<double>(budget);                                          \
        if constexpr (::gamut::test::kTimingBudgets) {                                                            \
            CHECK_MESSAGE(gamut_budget_measured_ < gamut_budget_limit_,                                           \
                          #measured " = " << gamut_budget_measured_ << ", budget " #budget " = " << gamut_budget_limit_); \
        } else {                                                                                                  \
            MESSAGE(#measured " = " << gamut_budget_measured_ << " (budget " << gamut_budget_limit_                \
                                    << " is checked in optimised builds without sanitizers only)");              \
        }                                                                                                         \
    } while (false)
