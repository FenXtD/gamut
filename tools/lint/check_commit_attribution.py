#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Reject AI-tool and coding-agent attribution trailers in commit messages."""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

TRAILER_RE = re.compile(
    r"^(?:Co-authored-by|Assisted-by|Generated-by|AI-Generated-By|"
    r"Tool-Generated-By):\s*(?P<value>.+?)\s*$",
    re.IGNORECASE | re.MULTILINE,
)

# These identify AI products/providers in attribution trailers. Human co-authors
# remain valid; the rule is about assigning contributor credit to software.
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


def violations(message: str) -> list[str]:
    """Return prohibited AI attribution trailer lines in a commit message."""
    return [
        line.strip()
        for line in message.splitlines()
        if (match := TRAILER_RE.match(line)) and AI_IDENTITY_RE.search(match.group("value"))
    ]


def messages_in_range(revision_range: str) -> list[tuple[str, str]]:
    """Read commit hashes and full messages in a Git revision range."""
    try:
        output = subprocess.check_output(
            ["git", "log", "--no-show-signature", "--format=%H%x1f%B%x1e", revision_range],
            text=True,
            encoding="utf-8",
            errors="replace",
        )
    except subprocess.CalledProcessError as exc:
        raise RuntimeError(f"could not inspect Git revision range: {revision_range}") from exc

    results: list[tuple[str, str]] = []
    for record in output.split("\x1e"):
        record = record.lstrip("\r\n")
        if not record or "\x1f" not in record:
            continue
        commit_sha, message = record.split("\x1f", 1)
        results.append((commit_sha.strip(), message))
    return results


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--message-file", type=Path, help="check one commit-message file")
    source.add_argument("--range", dest="revision_range", help="check commits in a Git range, e.g. BASE..HEAD")
    args = parser.parse_args()

    try:
        if args.message_file:
            message = args.message_file.read_text(encoding="utf-8", errors="replace")
            commits = [("commit message", message)]
        else:
            commits = messages_in_range(args.revision_range)
    except (OSError, RuntimeError) as exc:
        print(f"commit attribution check: {exc}", file=sys.stderr)
        return 2

    failures = 0
    for commit_sha, message in commits:
        for line in violations(message):
            print(f"{commit_sha}: prohibited AI-tool attribution trailer: {line}", file=sys.stderr)
            failures += 1

    if failures:
        print(
            f"commit attribution check failed: {failures} prohibited trailer(s) found. "
            "Credit genuine human co-authors; do not add AI tools or agents as contributors.",
            file=sys.stderr,
        )
        return 1

    print(f"commit attribution check passed ({len(commits)} commit message(s) checked).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
