#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Tests for the clang-tidy result cache in tools/lint/run_clang_tidy.py (ADR-2676): the
preprocessing command and what does and does not change a file's result key.
Run: python3 tests/tools/clang_tidy_cache_tests.py"""
from __future__ import annotations

import shutil
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.dont_write_bytecode = True  # keep __pycache__ out of the source tree
sys.path.insert(0, str(ROOT / "tools" / "lint"))
import run_clang_tidy as tidy  # noqa: E402

CXX = shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")


class PreprocessArgv(unittest.TestCase):
    def test_drops_outputs_and_launchers_and_keeps_flags(self) -> None:
        argv = ["/usr/bin/ccache", "/usr/bin/clang++", "-DGAMUT=1", "-I/inc", "-isystem", "/sys", "-std=c++20",
                "-MD", "-MT", "obj.o", "-MF", "obj.o.d", "-o", "obj.o", "-c", "/src/a.cpp"]
        self.assertEqual(tidy.preprocess_argv(argv),
                         ["/usr/bin/clang++", "-E", "-C", "-o", "-", "-DGAMUT=1", "-I/inc", "-isystem", "/sys",
                          "-std=c++20", "/src/a.cpp"])

    def test_joined_output_forms(self) -> None:
        argv = ["clang++", "-oobj.o", "-MFobj.d", "-MTobj.o", "-objcmt-migrate-literals", "a.cpp"]
        self.assertEqual(tidy.preprocess_argv(argv), ["clang++", "-E", "-C", "-o", "-", "-objcmt-migrate-literals", "a.cpp"])


@unittest.skipIf(CXX is None, "no C++ compiler")
class ResultKey(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = Path(tempfile.mkdtemp(prefix="gamut_tidy_cache_"))
        (self.dir / "inc").mkdir()
        self.header = self.dir / "inc" / "h.hpp"
        self.src = self.dir / "a.cpp"
        self.header.write_text("inline int twice(int x) { return 2 * x; }\n")
        self.src.write_text('#include "h.hpp"\nint f() { return twice(3); }\n')

    def tearDown(self) -> None:
        shutil.rmtree(self.dir, ignore_errors=True)

    def key(self, config: str = "cfg", extra: list[str] | None = None, defines: list[str] | None = None) -> str | None:
        entry = {"directory": str(self.dir),
                 "arguments": [CXX, *(defines or []), f"-I{self.dir / 'inc'}", "-c", str(self.src), "-o", "a.o"]}
        return tidy.result_key(config, "engine/a.cpp", entry, extra or [])

    def test_stable_for_the_same_input(self) -> None:
        self.assertIsNotNone(self.key())
        self.assertEqual(self.key(), self.key())

    def test_code_comment_header_flags_and_config_change_it(self) -> None:
        base = self.key()
        self.src.write_text('#include "h.hpp"\nint f() { return twice(4); }\n')
        code = self.key()
        self.assertNotEqual(code, base)
        # A NOLINT comment alone changes the result, so it must change the key.
        self.src.write_text('#include "h.hpp"\nint f() { return twice(4); } // NOLINT(misc-x): reason\n')
        comment = self.key()
        self.assertNotEqual(comment, code)
        self.header.write_text("inline int twice(int x) { return x + x; }\n")
        header = self.key()
        self.assertNotEqual(header, comment)
        self.assertNotEqual(self.key(defines=["-DEXTRA=1"]), header)
        self.assertNotEqual(self.key(config="other clang-tidy"), header)
        self.assertNotEqual(self.key(extra=["--quiet"]), header)

    def test_no_key_when_it_does_not_preprocess(self) -> None:
        self.src.write_text('#include "missing.hpp"\n')
        self.assertIsNone(self.key())


if __name__ == "__main__":
    unittest.main()
