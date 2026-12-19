---
trigger: always_on
description: Enforces Test-Driven Development (Red-Green-Refactor) for all new code and Hypothesis-Driven Debugging when diagnosing or fixing bugs, divergences, or regressions.
---
<!-- SPDX-License-Identifier: MIT -->

# TDD & Hypothesis-Driven Debugging Rule

All new code and bug fixes in this repository must follow strict Test-Driven Development (Red-Green-Refactor) and scientific hypothesis-driven debugging.

## 1. Strict Red-Green-Refactor (New Features & Behavior Changes)

1. **RED — Write a Failing Test First:**
   - Before writing production code, write a focused automated test describing the desired behavior (using the appropriate test harness: `CppUnit`/`UnitTester` under `src/tests/`, a standalone C/C++ regression test under `src/tests/system/kernel/`, an in-kernel test under `src/tests/system/kernel/unit/`, or a QEMU boot/integration test when testing kernel/hardware paths).
   - Build and run the test to verify it fails for the expected reason.
   - **Rule:** Never write production code until a failing test has been demonstrated (unless a path genuinely cannot be isolated in a test, in which case state why explicitly before proceeding).

2. **GREEN — Implement the Minimal Production Code:**
   - Write the smallest, cleanest production change required to make the failing test pass.
   - Re-run the new test and the relevant existing test suite to confirm all pass cleanly.

3. **REFACTOR — Clean, Simplify & Verify:**
   - Refactor production and test code for clarity, maintainability, and strict adherence to **DRY, KISS, and SOLID** principles.
   - Verify resource lifetimes, locking/concurrency, error handling, and zero regressions across affected targets and tests.

## 2. Hypothesis-Driven Debugging (Bugs, Divergences & Regressions)

When diagnosing or fixing any bug, divergence, or regression:

1. **Formulate a Clear Hypothesis:**
   - Before touching production code, clearly state the suspected root cause and exact failure mechanism.
   - Avoid guessing or making speculative edits based on reading code alone.

2. **Write a Validating Test (Target RED):**
   - Author a focused test isolating the hypothesized faulty behavior and run it.
   - **If RED:** The hypothesis is confirmed — proceed to implement the minimal fix.
   - **If GREEN:** The hypothesis is falsified — delete the test (unless it adds meaningful independent coverage), formulate a new hypothesis, and repeat.

3. **Implement Minimal Fix (Target GREEN):**
   - Apply the minimal production fix required to turn the validating test green.
   - Re-run affected tests to verify zero regressions and keep the regression test as part of the change.
