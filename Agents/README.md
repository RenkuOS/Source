<!-- SPDX-License-Identifier: MIT -->
# Agent skills for RenkuOS contributors

Skills and rules that a coding agent can load to review a change before it
becomes a pull request. They are plain Markdown plus a few scripts, and work
with any tool that reads the `SKILL.md` format.

`AGENTS.md` at the top of the tree stays the authority for how agents work
here. Nothing in this folder changes project policy: where a skill and
`AGENTS.md` or the governance documents in `RenkuOS/PlanAndGovernance`
disagree, the documents win.

## What is here

| Path | What it does |
| :--- | :--- |
| `skills/strict-code-reviewer/` | Pre-PR review of C/C++ changes: memory and lifetimes, ABI, locking and interrupts, security, architecture, and the `REVIEW.md` gates. `references/renkuos-pr-checklist.md` holds the defect catalog; `scripts/pr-preflight.sh` checks size, commits, and style locally. |
| `skills/security-reviewer/` | Defensive security audit by subsystem. `references/linux-cve-patterns-for-renku.md` maps recent Linux kernel CVE classes to RenkuOS and Haiku primitives. |
| `skills/cpp-tdd/` | Test-first workflow for C/C++ changes with the tree's test harnesses. |
| `rules/` | Two short always-on rules: test-first with hypothesis-driven debugging, and DRY/KISS/SOLID. |

## Using them

Copy or symlink the folders under `skills/` into the directory your tool reads
skills from, for example `.claude/skills/` for Claude Code or `.agents/skills/`
for tools that use that layout. The rules are meant to be loaded on every task;
how to do that depends on the tool.

`pr-preflight.sh` needs only `git` and `python3`:

    Agents/skills/strict-code-reviewer/scripts/pr-preflight.sh --base origin/main --head HEAD

It is stricter than the `policy checks` job in a few places (it fails on a
commit subject over 72 characters, for one), so a pass here does not replace
CI and a failure here is not always a CI failure.

## What to expect from them

- They report; they do not decide. A skill's verdict or grade is the tool's
  reading of the change, not a review and not an approval.
- The contributor answers for every line they submit and every claim in the
  pull request (`AGENTS.md`, "Core Principles"). Check what a skill reports
  against the code before acting on it.
- A skill cannot test hardware. It can only ask whether a hardware test was
  run on the latest commit.
