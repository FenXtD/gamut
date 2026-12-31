# GitHub Copilot instructions

Before making any change, read and follow:
- Repository-root AGENTS.md.
- CONTRIBUTING.md.
- docs/AGENT_ORCHESTRATION.md when acting as part of the autonomous agent group.

Use a separate short-lived branch and isolated worktree for every independent task. Never commit or
push directly to main. Submit changes through a pull request targeting main, include validation
evidence, and do not bypass required checks or maintainer review.

Never add AI tools, models, providers or coding agents as commit co-authors or attribution trailers.
Preserve genuine human co-authors and never falsify a human author's or committer's identity. Run
python3 tools/lint/check_commit_attribution.py against the commit message and obey the repository
hook and CI check.
