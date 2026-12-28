---
name: renku-pr-submit
description: >-
  Prepare, audit, fix, verify, and upload a RenkuOS pull request. Runs
  strict-code-reviewer and security-reviewer upfront, resolves all findings
  with tests and builds, verifies pr-preflight.sh and AGENTS.md/REVIEW.md
  gates, pushes the branch to the contributor's fork, and opens or updates
  the PR on RenkuOS/Source. Use when the user asks to submit, upload, or
  open a PR to RenkuOS with full pre-submission review.
license: MIT
---
<!-- SPDX-License-Identifier: MIT -->

# RenkuOS PR Submit Workflow

End-to-end pre-submission pipeline for `RenkuOS/Source` pull requests. Runs
`strict-code-reviewer` and `security-reviewer`, fixes every discovered issue
upfront, re-verifies builds/tests/policy gates, and uploads the PR to
`RenkuOS/Source`.

`AGENTS.md` and `RenkuOS/PlanAndGovernance` (`REVIEW.md`, `CONTRIBUTING.md`,
`DECISIONS.md`) remain authoritative; never bypass a policy gate or push
directly to `main`.

## Steps

### 1. Gather Scope & Run Initial Preflight
1. Inspect `git status`, current branch, and the full commit/diff range
   against the upstream base (`origin/main` or `renku/main`):
   ```bash
   git status -s
   git log --oneline <base>..HEAD
   git diff --stat <base>..HEAD
   ```
2. Run the local preflight checker:
   ```bash
   Agents/skills/strict-code-reviewer/scripts/pr-preflight.sh \
     --base <base> --head HEAD
   ```
3. Check `REVIEW.md` structural gates upfront:
   - **Size cap (§2):** Keep total diff under 1,000 changed lines (or prepare
     an explicit split plan before proceeding).
   - **High-risk path isolation (§4):** Flag changes under
     `src/system/kernel/**`, `src/system/boot/**`,
     `src/system/runtime_loader/**`, `libroot`, kernel busses, filesystem
     write paths, package kit/packagefs, key handling, `headers/os/**`, or
     build system — never bundle them into an unrelated driver/app PR, and
     prepare a **Revert Plan** in the PR body.

### 2. Run `strict-code-reviewer` and `security-reviewer` Upfront
1. Load and execute both skills against the full `<base>..HEAD` diff (run
   both in parallel subagents for multi-file diffs, or directly for small
   changes):
   - [strict-code-reviewer](../strict-code-reviewer/SKILL.md)
   - [security-reviewer](../security-reviewer/SKILL.md)
2. Collect every finding (Critical, High, Medium, and policy/hygiene
   blockers) with exact file paths, line numbers, and root causes.

### 3. Fix All Findings Upfront (TDD + Clean Architecture)
1. Address every Critical, High, Medium, and blocking policy finding before
   pushing. Do not defer real correctness, locking, ABI, lifetime, or
   security defects to follow-up PRs.
2. Follow TDD for bug fixes and new logic: add or update focused regression
   tests (host ASan/UBSan unit tests and/or Haiku test harnesses) that fail
   before the fix and pass after.
3. Keep changes minimal, focused, and compliant with DRY, KISS, SOLID, and
   Haiku coding style (`clang-format` on changed lines only; no unrelated
   formatting churn).
4. If non-trivial code changes were made while fixing findings, run a
   focused re-audit pass with `strict-code-reviewer` and `security-reviewer`
   on the updated diff until zero blocking/high issues remain.

### 4. Build, Test & Re-Verify Preflight
1. Build every affected target (and `x86_gcc2h` hybrid where applicable for
   Tier 1 compatibility).
2. Run all relevant unit tests (host `-Wall -Wextra -Werror -fsanitize=address,undefined`
   tests and Haiku `SimpleTest`/`UnitTester` targets). Never claim a change
   works merely because it compiles.
3. **Kernel / boot / driver QEMU verification:** Whenever the PR touches
   kernel code (`src/system/kernel/**`, `src/add-ons/kernel/**`,
   `src/system/boot/**`, or kernel headers):
   - Build a clean QEMU test image from `RenkuOS/Source:main` with **only
     this PR applied** if the PR is independent.
   - If the PR depends on other unmerged PRs, stack all prerequisite
     dependent PRs onto `RenkuOS/Source:main` first, apply this PR on top,
     and build the QEMU image from that exact stack (never test only inside
     an unrelated integration branch).
   - Boot and verify the built image in QEMU (capturing the serial/boot log
     and confirming clean boot plus relevant runtime checks with zero
     KDL/panics), and **include the QEMU boot/verification log excerpt (plus
     any stacked prerequisite PR numbers) in the PR description**.
4. Re-run `pr-preflight.sh` on the final commits:
   ```bash
   Agents/skills/strict-code-reviewer/scripts/pr-preflight.sh \
     --base <base> --head HEAD
   ```
5. Verify commit hygiene on every commit in `<base>..HEAD`:
   - Human `Author:`, `Signed-off-by:` trailer (`git commit -s`), and
     `Assisted-by:` trailer when machine assistance substantially
     contributed.
   - Imperative `subsystem: ` subject `<= 72` characters.
   - SPDX license header on every new file (MIT for new RenkuOS code).
   - Paired `Ported-from:` and `Ported-from-license:` trailers for any
     imported/ported code.

### 5. Push to Fork & Open/Update PR on `RenkuOS/Source`
1. Push the feature branch to the contributor's fork remote (never to
   upstream `main`):
   ```bash
   git push -u <fork-remote> HEAD:refs/heads/<branch-name>
   ```
2. Open a new PR (or update an existing PR's description) on `RenkuOS/Source`
   using `gh pr create` / `gh pr edit`:
   ```bash
   gh pr create --repo RenkuOS/Source \
     --base main \
     --head <fork-owner>:<branch-name> \
     --title "<subsystem>: <short imperative summary>" \
     --body "<structured PR description>"
   ```
3. Include in the PR description (for human review before merge):
   - **Summary:** What changed and why.
   - **Pre-submission review:** Brief note of any issues caught and fixed by
     `strict-code-reviewer` and `security-reviewer`.
   - **How this was tested:** Exact commands run, clearly separating compile
     checks, host unit tests, QEMU boot/smoke tests (with the captured QEMU
     serial/boot log attached or pasted in a collapsible `<details>` block
     whenever kernel code is touched), and physical hardware tests (including
     device model and PCI/USB ID for driver changes).
   - **Revert Plan:** Required when touching `REVIEW.md §4` high-risk paths.

### 6. Report Back to the Contributor
Return the PR URL, branch/commit SHA, summary of reviewer findings fixed
upfront, verification results, and any remaining checks (e.g., CI or
physical hardware testing) that the contributor should confirm.
