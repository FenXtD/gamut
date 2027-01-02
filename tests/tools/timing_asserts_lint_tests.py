#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Tests for tools/lint/check_timing_asserts.py (ADR-2677): which wall-clock assertions in a test
source are reported and which are not.
Run: python3 tests/tools/timing_asserts_lint_tests.py"""
from __future__ import annotations

import shutil
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.dont_write_bytecode = True  # keep __pycache__ out of the source tree
sys.path.insert(0, str(ROOT / "tools" / "lint"))
import check_timing_asserts as lint  # noqa: E402

PRELUDE = """#include <chrono>
TEST_CASE("x") {
    const auto t0 = std::chrono::steady_clock::now();
    work();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const double per_frame = ms / 60.0;
    const int count = 3;
"""


class Findings(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = Path(tempfile.mkdtemp(prefix="gamut_timing_lint_"))

    def tearDown(self) -> None:
        shutil.rmtree(self.dir, ignore_errors=True)

    def lines(self, body: str) -> list[int]:
        path = self.dir / "t.cpp"
        path.write_text(PRELUDE + body + "}\n", encoding="utf-8")
        base = PRELUDE.count("\n")
        return [int(f.split(":")[1]) - base for f in lint.check_file(path, "tests/t.cpp")]

    def test_unguarded_budgets_are_reported(self) -> None:
        self.assertEqual(self.lines("    CHECK(ms < 20.0);\n"), [1])
        self.assertEqual(self.lines("    CHECK(per_frame <= 2.0 * 10.0);\n"), [1])
        self.assertEqual(self.lines("    CHECK_LT(ms, 5.0);\n"), [1])
        self.assertEqual(self.lines("    CHECK_MESSAGE(ms < 5.0, \"slow\");\n"), [1])
        self.assertEqual(self.lines("    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));\n"), [1])

    def test_derived_and_reassigned_values_are_timed(self) -> None:
        self.assertEqual(self.lines("    double best = 1e9;\n    best = std::min(best, ms);\n    REQUIRE(best < 1.0);\n"),
                         [3])

    def test_the_budget_macro_and_other_comparisons_are_not(self) -> None:
        self.assertEqual(self.lines("    GAMUT_CHECK_BUDGET(ms, 20.0);\n"), [])
        self.assertEqual(self.lines("    CHECK(ms > 0.0);\n    CHECK(count < 4);\n    MESSAGE(ms << \" ms\");\n"), [])
        self.assertEqual(self.lines("    CHECK_FALSE(ms < 0.0);\n"), [])

    def test_optimised_only_branches_are_not_reported(self) -> None:
        self.assertEqual(self.lines("#ifdef NDEBUG\n    CHECK(ms < 20.0);\n#endif\n"), [])
        self.assertEqual(self.lines("#if defined(NDEBUG) && !GAMUT_TEST_SANITIZED\n    CHECK(ms < 20.0);\n#endif\n"), [])
        self.assertEqual(self.lines("#if !defined(NDEBUG)\n    CHECK(ms < 200.0);\n#else\n    CHECK(ms < 20.0);\n#endif\n"),
                         [2])

    def test_debug_or_sanitizer_branches_are_reported(self) -> None:
        self.assertEqual(self.lines("#if defined(NDEBUG) || defined(__SANITIZE_ADDRESS__)\n    CHECK(ms < 20.0);\n#endif\n"),
                         [2])
        self.assertEqual(self.lines("#ifndef NDEBUG\n    CHECK(ms < 200.0);\n#endif\n"), [2])
        self.assertEqual(self.lines("#if defined(NDEBUG) && X\n#else\n    CHECK(ms < 200.0);\n#endif\n"), [3])

    def test_a_marked_termination_bound_is_not_reported(self) -> None:
        self.assertEqual(self.lines("    CHECK(ms < 6000.0); // termination bound: the loop stops\n"), [])
        self.assertEqual(self.lines("    // termination bound: cancel returns\n    CHECK(ms < 6000.0);\n"), [])
        self.assertEqual(self.lines("    // some other note\n    CHECK(ms < 6000.0);\n"), [2])

    def test_files_without_a_clock_are_skipped(self) -> None:
        path = self.dir / "u.cpp"
        path.write_text("TEST_CASE(\"y\") {\n    const double ms = rewind_ms();\n    CHECK(ms < 5.0);\n}\n", encoding="utf-8")
        self.assertEqual(lint.check_file(path, "tests/u.cpp"), [])


class Tree(unittest.TestCase):
    def test_the_repository_is_clean(self) -> None:
        files = sorted(p for p in (ROOT / "tests").rglob("*.cpp"))
        found = [f for p in files for f in lint.check_file(p, p.relative_to(ROOT).as_posix())]
        self.assertEqual(found, [])


if __name__ == "__main__":
    unittest.main()
