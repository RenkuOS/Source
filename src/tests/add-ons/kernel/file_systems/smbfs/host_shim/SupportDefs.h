/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 */

// minimal host-build shim for Haiku's SupportDefs.h
#ifndef SUPPORT_DEFS_H
#define SUPPORT_DEFS_H
#include <stdint.h>
#include <stddef.h>
typedef int8_t int8; typedef uint8_t uint8;
typedef int16_t int16; typedef uint16_t uint16;
typedef int32_t int32; typedef uint32_t uint32;
typedef int64_t int64; typedef uint64_t uint64;
typedef int32_t status_t;
typedef uint8_t uchar;
typedef int32_t ssize32;
typedef int64_t bigtime_t;
#ifndef B_OK
#define B_OK 0
#define B_ERROR -1
#define B_NO_MEMORY -0x7ffffff0
#define B_NO_ERROR 0
#endif
#ifndef B_BAD_DATA
#define B_BAD_DATA (-0x80000000 + 0x1000 + 16)
#define B_BUFFER_OVERFLOW (-0x80000000 + 0x7000 + 3)
#endif
#ifndef B_INTERRUPTED
#include <errno.h>
#define B_INTERRUPTED EINTR
#endif
// the values mirror Haiku's Errors.h so host tests compare equal
#ifndef B_ENTRY_NOT_FOUND
#define B_PERMISSION_DENIED (-0x80000000 + 2)
#define B_FILE_EXISTS (-0x80000000 + 0x7000 + 2)
#define B_ENTRY_NOT_FOUND (-0x80000000 + 0x7000 + 3)
#define B_NAME_TOO_LONG (-0x80000000 + 0x7000 + 4)
#define B_IS_A_DIRECTORY (-0x80000000 + 0x7000 + 9)
#endif
#ifndef min_c
#define min_c(a,b) ((a)<(b)?(a):(b))
#endif
#endif
