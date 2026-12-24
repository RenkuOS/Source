---
name: cpp-tdd
description: >-
  C/C++ Test-Driven Development workflow for RenkuOS/Haiku. Enforces the
  Red-Green-Refactor loop, hypothesis-driven bug debugging, DRY/KISS/SOLID
  refactoring discipline, and verification using RenkuOS/Haiku test harnesses
  (CppUnit/UnitTester, kernel regression tests, and kernel_unit_tests).
license: MIT
---
<!-- SPDX-License-Identifier: MIT -->

# C/C++ Test-Driven Development (TDD)

This skill guides the agent to follow strict Test-Driven Development principles when implementing C/C++ features, fixing bugs, or refactoring code in RenkuOS.

## When This Skill Is Used

Invoke this skill whenever adding a new C/C++ module, implementing new features, fixing kernel/driver/userspace bugs, or writing tests. Every behavior change must be backed by reproducible automated tests before production code is written.

## Core TDD Workflow (Red-Green-Refactor)

```text
       +---------------------------------------------+
       |  1. RED: Write a failing test for desired   |
       |     behavior or bug reproduction            |
       +----------------------+----------------------+
                              |
                              v
       +---------------------------------------------+
       |  2. GREEN: Implement minimal production     |
       |     code required to pass the test          |
       +----------------------+----------------------+
                              |
                              v
       +---------------------------------------------+
       |  3. REFACTOR: Apply DRY, KISS & SOLID,      |
       |     verify lifetimes, locks & zero leaks    |
       +---------------------------------------------+
```

### 1. RED Phase (Write Failing Test First)
- Identify the target interface, kernel contract, or bug scenario.
- Choose the narrowest test harness that exercises the real contract:
  - **Userspace kits/libs/servers**: `CppUnit` test addon built for `UnitTester` (`UnitTestLib`) under `src/tests/kits/`, `src/tests/libs/`, or `src/tests/servers/`.
  - **Kernel syscalls / POSIX / userspace-observable kernel behavior**: Focused C/C++ test binary under `src/tests/system/kernel/` registered in `src/tests/system/kernel/Jamfile`.
  - **Internal kernel primitives (locks, slab, VM helpers, etc.)**: In-kernel unit test under `src/tests/system/kernel/unit/` (`KernelAddon kernel_unit_tests`).
  - **Boot / hardware / subsystem integration**: `src/tests/qemu-boot-test` or targeted QEMU verification.
- Build and run the test target to verify that it **fails for the expected reason**.
- **Rule**: Never write production code until a failing test has been demonstrated.

### 2. GREEN Phase (Make It Pass)
- Write the minimal, cleanest production code required to satisfy the failing test.
- Match surrounding RenkuOS/Haiku coding style and avoid unrelated changes.
- Re-run the new test and existing relevant tests to verify all pass cleanly.

### 3. REFACTOR Phase (Clean & Verify)
- Refactor production and test code to enforce:
  - **DRY**: Eliminate duplicated logic, magic constants, and repeated validation.
  - **KISS**: Simplify branching, remove speculative complexity, keep control flow obvious.
  - **SOLID**: Keep functions/classes single-responsibility, interfaces minimal, and dependencies cleanly separated for testability.
- Verify memory safety, RAII / error-path cleanup, lock ordering, and ABI/header hygiene.
- Re-run tests after refactoring to confirm everything stays green.

## Hypothesis-Driven Bug Debugging Workflow

When fixing bugs, divergences, or regressions:

1. **Formulate a Hypothesis**: Before touching production code, clearly state the suspected root cause and failure mechanism.
2. **Write a Validating Test (RED)**: Write a focused test asserting the failing condition under that hypothesis.
   - **If RED**: Hypothesis confirmed → proceed to implement the minimal production fix.
   - **If GREEN**: Hypothesis falsified → delete the invalid test (unless it adds genuine independent coverage), formulate a new hypothesis, and repeat.
3. **Fix and Verify (GREEN)**: Implement the minimal fix, verify the new test turns green, confirm no regressions in existing tests, and keep the regression test.

## Testing Guidelines for RenkuOS / Haiku

- **Focused & Deterministic Tests**: Avoid flaky sleeps/polling where synchronization primitives (`sem`, `condvar`, pipes, `wait_for_thread`) can make assertions deterministic.
- **Explicit Assertions**: Check exact return codes (`B_OK`, `B_BAD_VALUE`, `errno`, etc.) and edge cases (boundary sizes, `NULL`/invalid inputs, concurrent/error paths).
- **Resource Cleanup**: Tests must clean up temporary files, ports, areas, threads, and semaphores even on failure paths.
- **Build & Verify**: Build affected targets with `jam` in the active build directory (e.g. `generated`), run the test on the appropriate target/QEMU environment, and clearly distinguish runtime-verified results from compile-only checks.
