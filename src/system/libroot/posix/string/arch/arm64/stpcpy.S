/*
 * stpcpy - copy a string returning pointer to end.
 *
 * Copyright (c) 2020, Arm Limited.
 * SPDX-License-Identifier: MIT OR Apache-2.0 WITH LLVM-exception
 *
 * Ported-from: Arm Optimized Routines v26.07 (4be260a5117480382690c6d8c300bc784e927d76),
 *   string/aarch64/stpcpy.S
 * Ported-from-license: MIT (upstream: MIT OR Apache-2.0 WITH LLVM-exception)
 * Changes: none (the Haiku entry points are in strcpy.S).
 */

#define BUILD_STPCPY 1

#include "strcpy.S"
