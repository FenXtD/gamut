# Instructions for coding agents

Read `CONTRIBUTING.md` before changing the repository. Follow its engineering, testing, documentation, and branch rules. These instructions apply to every automated coding agent working in this repository, regardless of provider or interface.

## Do not touch Finished subsystems

`docs/KNOWN_LIMITATIONS.md` marks some subsystems **Finished** and lists their frozen paths under "Finished subsystems are frozen". Until at least half of the subsystems in that table are Finished, do not edit those paths at all: no features, refactors, renames, clean-ups, formatting or test rewrites. Work on subsystems that are not finished instead. The only exceptions are a security vulnerability, a crash or data loss found in real use, or a build break caused by a compiler or pinned-dependency update, fixed minimally with a test and an ADR that says why it could not wait (ADR-1335). Never promote or demote a subsystem's maturity to or from Finished yourself; that is the maintainer's call.

## Commit attribution is strict

- Do not add an AI assistant, coding agent, model, provider, or automated service as a co-author or contributor in commit metadata.
- Never add `Co-authored-by: Perplexity` or an equivalent Perplexity identity. The same rule applies to every other AI agent or service, including OpenAI/ChatGPT/Codex, Anthropic/Claude, Gemini, GitHub Copilot, Cursor, Codeium/Windsurf, Devin, and tools not listed here.
- Do not use `Co-authored-by`, `Assisted-by`, `Generated-by`, `AI-Generated-By`, or similar trailers to credit software tools or agents.
- Preserve genuine human co-authors and required human sign-offs. Never remove, invent, or alter a human contributor's authorship.
- Never change an existing commit's author or committer identity to conceal or misrepresent who made it. Do not rewrite published history.

Before creating a commit, run:

```bash
python3 tools/lint/check_commit_attribution.py --message-file <commit-message-file>
```

Install the repository's commit-message hook so local commits are rejected before they are created:

```bash
chmod +x .githooks/commit-msg
git config --local core.hooksPath .githooks
```

GitHub web/API-created commits do not run local hooks. The `Commit attribution` GitHub Actions workflow checks new commits on pushes and pull requests. Keep that check enabled; require it in branch protection/rulesets to block pull-request merges.
