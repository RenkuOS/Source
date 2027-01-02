<!-- SPDX-License-Identifier: MIT -->
# Agent skills for RenkuOS contributors

Skills and rules that a coding agent can load to review a change before it
becomes a pull request, or to help a reviewer once it is one. They are plain
Markdown plus a few scripts, and work with any tool that reads the `SKILL.md`
format.

`AGENTS.md` at the top of the tree stays the authority for how agents work
here. Nothing in this folder changes project policy: where a skill and
`AGENTS.md` or the governance documents in `RenkuOS/PlanAndGovernance`
disagree, the documents win.

## What is here

| Path | What it does |
| :--- | :--- |
| `skills/strict-code-reviewer/` | Pre-PR review of C/C++ changes: memory and lifetimes, ABI, locking and interrupts, security, architecture, and the `REVIEW.md` gates. `references/renkuos-pr-checklist.md` holds the defect catalog; `scripts/pr-preflight.sh` checks size, commits, and style locally. |
| `skills/security-reviewer/` | Defensive security audit by subsystem. `references/kernel-vuln-patterns.md` ranks kernel bug classes from Linux CVEs by severity, FreeBSD and OpenBSD advisories, and known exploited bugs, and maps them to RenkuOS; `scripts/refresh-cve-sources.py` refreshes its tables. |
| `skills/renkuos-pr-review/` | For reviewers: reviews one pull request by number against the governance documents, which it fetches on every run. Read-only; it drafts a comment for a human to check and post. See its `README.md`. |
| `agents/renkuos-code-reviewer.md` | A read-only reviewer subagent for a diff, branch, or commit range, for tools that support subagents. |
| `skills/cpp-tdd/` | Test-first workflow for C/C++ changes with the tree's test harnesses. |
| `skills/renku-pr-submit/` | End-to-end PR submission workflow: runs `strict-code-reviewer` and `security-reviewer`, fixes findings upfront, verifies builds/tests/`pr-preflight.sh`, and uploads the PR to `RenkuOS/Source`. |
| `rules/` | Two short always-on rules: a preference for test-first work with hypothesis-driven debugging, and DRY/KISS/SOLID. |

## Using them

`AGENTS.md` points here, so a tool that reads it can open a `SKILL.md` from
this folder when you ask for it by name. That is all the pointer does. For a
skill to show up as a command, or to load by itself when a task matches its
description, the tool has to find it in its own skills directory.

Symlink the skills there from the top of the tree. For Claude Code:

    mkdir -p .claude/skills
    for s in Agents/skills/*; do ln -s "../../$s" .claude/skills/; done

For tools that read `.agents/skills/`, Antigravity among them:

    mkdir -p .agents/skills
    for s in Agents/skills/*; do ln -s "../../$s" .agents/skills/; done

For any other tool, look up where it reads skills from and link or copy the
folders under `skills/` there. A symlink follows the tree; a copy has to be
refreshed by hand when the skills change.

The rules are meant to be loaded on every task. Link them the same way into
the tool's rules directory if it has one (`.agents/rules/`, `.claude/rules/`):

    mkdir -p .agents/rules
    for r in Agents/rules/*; do ln -s "../../$r" .agents/rules/; done

The tree does not ignore these tool directories. Keep the links out of your
commits, for example by listing the directories in `.git/info/exclude`.

`pr-preflight.sh` needs only `git` and `python3`:

    Agents/skills/strict-code-reviewer/scripts/pr-preflight.sh --base origin/main --head HEAD

It repeats the size, sign-off, trailer, and license checks of the `policy
checks` job (`.github/workflows/lint.yml`) and is meant to agree with it on
those. It is stricter in two places: it fails on a commit subject over 72
characters, where CI only warns, and it wants a license line on new scripts,
Markdown files, and Jamfiles, where CI looks at C, C++, and assembly only. The
rest of what it prints (`REVIEW.md` §4 paths, style, risky calls) are warnings
that CI does not give. A pass here does not replace CI.

## What to expect from them

- They report; they do not decide. A skill's verdict or grade is the tool's
  reading of the change, not a review and not an approval.
- The contributor answers for every line they submit and every claim in the
  pull request (`AGENTS.md`, "Core Principles"). Check what a skill reports
  against the code before acting on it.
- A skill cannot test hardware. It can only ask whether a hardware test was
  run on the latest commit.
