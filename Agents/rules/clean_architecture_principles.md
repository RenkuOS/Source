---
trigger: always_on
description: Enforces DRY, KISS, and SOLID software engineering principles for all new and modified code while respecting RenkuOS/Haiku style and scope rules.
---
<!-- SPDX-License-Identifier: MIT -->

# Clean Architecture Principles (DRY, KISS & SOLID)

All new and modified code must adhere to **DRY**, **KISS**, and **SOLID** principles while matching surrounding RenkuOS/Haiku coding style and keeping diffs focused (no unrelated refactors).

## DRY (Don't Repeat Yourself)
- Maintain a single source of truth for constants, invariants, data layouts, validation rules, and business/kernel logic.
- Extract cohesive helper functions or shared types instead of duplicating non-trivial logic across files or branches.
- Avoid premature abstraction: do not force unrelated subsystems into a shared generic layer just because two snippets look superficially similar.

## KISS (Keep It Simple, Stupid)
- Prefer the smallest, clearest, most direct design that solves the actual requirement.
- Avoid speculative generality, unnecessary layers of indirection, clever tricks, and over-engineering.
- Prefer existing RenkuOS/Haiku idioms, primitives, and data structures over inventing new frameworks.

## SOLID
- **Single Responsibility (SRP):** Each module, class, and function must have one clear responsibility and reason to change. Break up god functions and monolithic classes into small, well-named units with clear ownership.
- **Open/Closed (OCP):** Structure extensible behavior via clean interfaces, composition, callbacks, or data tables when real variation exists, rather than growing brittle `switch`/`if-else` chains.
- **Liskov Substitution (LSP):** Subclasses, driver hooks, and interface implementations must honor base contracts, return codes, locking expectations, and preconditions/postconditions without surprising callers.
- **Interface Segregation (ISP):** Keep headers, structs, and abstract interfaces minimal and focused so callers do not depend on methods, locks, or fields they do not use.
- **Dependency Inversion (DIP):** Where practical and idiomatic, decouple core logic from concrete I/O, hardware registers, or global state through narrow seams/interfaces so components remain modular and unit-testable under TDD.
