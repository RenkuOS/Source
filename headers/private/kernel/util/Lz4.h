/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef KERNEL_UTIL_LZ4_H
#define KERNEL_UTIL_LZ4_H


/*
 * LZ4 block format compressor and decompressor.
 *
 * Written from the LZ4 block format description only:
 * https://github.com/lz4/lz4/blob/dev/doc/lz4_Block_format.md
 *
 * Only the raw block format is implemented (no frame format, no
 * dictionaries). Both functions are reentrant: they use no static mutable
 * state and never allocate.
 */


#include <stddef.h>
#include <sys/types.h>


/* Size of the work memory lz4_compress() needs. It must be 4-byte aligned. */
#define LZ4_WORK_MEMORY_SIZE	16384


/*
 * Compresses srcSize bytes from src into dst.
 *
 * Returns the size of the compressed block, or 0 when it does not fit into
 * dstCapacity bytes (the caller then stores the data uncompressed), or
 * B_BAD_VALUE for invalid arguments. workMemory must point to
 * LZ4_WORK_MEMORY_SIZE bytes; its contents need not be initialized.
 */
ssize_t lz4_compress(const void* src, size_t srcSize, void* dst,
	size_t dstCapacity, void* workMemory);

/*
 * Decompresses the LZ4 block of srcSize bytes at src into dst.
 *
 * Returns the number of bytes written to dst, B_BAD_DATA if the block is
 * malformed, or B_BUFFER_OVERFLOW if it would decompress to more than
 * dstCapacity bytes. It never reads outside [src, src + srcSize) and never
 * writes outside [dst, dst + dstCapacity), whatever the input.
 */
ssize_t lz4_decompress(const void* src, size_t srcSize, void* dst,
	size_t dstCapacity);


#endif	// KERNEL_UTIL_LZ4_H
