/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * libjxl generates this header in its CMake build; this is the equivalent
 * for a shared libjxl built with GCC.
 */
#ifndef JXL_EXPORT_H
#define JXL_EXPORT_H

#define JXL_EXPORT __attribute__((visibility("default")))
#define JXL_DEPRECATED __attribute__((__deprecated__))

#endif	// JXL_EXPORT_H
