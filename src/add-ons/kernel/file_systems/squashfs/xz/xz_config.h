/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef XZ_CONFIG_H
#define XZ_CONFIG_H

// Environment for XZ Embedded in the squashfs kernel add-on.

// squashfs decodes each block into one buffer with a preallocated
// dictionary; mksquashfs -Xbcj can add any of the branch filters, and
// MicroLZMA decodes the raw LZMA of lzma-compressed images
#define XZ_DEC_PREALLOC
#define XZ_DEC_MICROLZMA
#define XZ_DEC_X86
#define XZ_DEC_ARM
#define XZ_DEC_ARMTHUMB
#define XZ_DEC_ARM64
#define XZ_DEC_RISCV
#define XZ_DEC_POWERPC
#define XZ_DEC_IA64
#define XZ_DEC_SPARC

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "xz.h"

#define kmalloc_obj(type) malloc(sizeof(type))
#define kfree(ptr) free(ptr)
#define vmalloc(size) malloc(size)
#define vfree(ptr) free(ptr)

#define memeq(a, b, size) (memcmp(a, b, size) == 0)
#define memzero(buf, size) memset(buf, 0, size)

#ifndef min
#	define min(x, y) ((x) < (y) ? (x) : (y))
#endif
#define min_t(type, x, y) min(x, y)

#define fallthrough __attribute__((__fallthrough__))

#ifndef __always_inline
#	define __always_inline inline __attribute__((__always_inline__))
#endif

static inline uint32_t
get_unaligned_le32(const uint8_t* buf)
{
	return (uint32_t)buf[0] | ((uint32_t)buf[1] << 8)
		| ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
}


static inline uint32_t
get_unaligned_be32(const uint8_t* buf)
{
	return ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16)
		| ((uint32_t)buf[2] << 8) | (uint32_t)buf[3];
}


static inline void
put_unaligned_le32(uint32_t value, uint8_t* buf)
{
	buf[0] = (uint8_t)value;
	buf[1] = (uint8_t)(value >> 8);
	buf[2] = (uint8_t)(value >> 16);
	buf[3] = (uint8_t)(value >> 24);
}


static inline void
put_unaligned_be32(uint32_t value, uint8_t* buf)
{
	buf[0] = (uint8_t)(value >> 24);
	buf[1] = (uint8_t)(value >> 16);
	buf[2] = (uint8_t)(value >> 8);
	buf[3] = (uint8_t)value;
}

#define get_le32 get_unaligned_le32

#endif	// XZ_CONFIG_H
