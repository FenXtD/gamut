#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Remove prohibited AI-tool attribution trailers from a commit message on stdin."""

from __future__ import annotations

import re
import sys

TRAILER_RE = re.compile(
    r"^(?:Co-authored-by|Assisted-by|Generated-by|AI-Generated-By|"
    r"Tool-Generated-By):\s*(?P<value>.+?)\s*$",
    re.IGNORECASE,
)

AI_IDENTITY_RE = re.compile(
    r"(?:"
    r"\bperplexity\b|@[^\s<>]*perplexity\.ai\b|"
    r"\bopenai\b|\bchatgpt\b|\bcodex\b|"
    r"\banthropic\b|\bclaude(?:\s+code)?\b|"
    r"\bgemini\b|\bgithub\s+copilot\b|\bcopilot\b|"
    r"\bcursor\b|\bcodeium\b|\bwindsurf\b|"
    r"\bdevin\b|\btabnine\b|\baider\b|"
    r"\bsourcegraph\s+cody\b|\bcontinue\.dev\b|"
    r"\breplit\s+agent\b|\bamazon\s+q\b|"
    r"\bjetbrains\s+ai\b|\bsupermaven\b"
    r")",
    re.IGNORECASE,
)


def main() -> int:
    original = sys.stdin.read()
    kept: list[str] = []
    for line in original.splitlines():
        match = TRAILER_RE.match(line)
        if match and AI_IDENTITY_RE.search(match.group("value")):
            continue
        kept.append(line)

    while kept and not kept[-1].strip():
        kept.pop()

    sys.stdout.write("\n".join(kept))
    if kept:
        sys.stdout.write("\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
