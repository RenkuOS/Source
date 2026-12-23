/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * readv() and writev() with empty vectors in the list, in particular as the
 * first element: the empty vectors are passed over, whatever their base is,
 * and the data goes to and comes from the buffers of the other vectors.
 *
 * usage: vector_io_empty_first_test <raw device> <file>
 *
 * The raw device is a node with an I/O hook and no file cache, where
 * readv_pos()/writev_pos() are done as one vectored request; the regular
 * file takes the path through the file cache. The first 64 KiB of both are
 * overwritten: use a scratch disk.
 *
 * Needs a kernel that keeps empty vectors out of vectored device I/O. Do
 * not run it on an older kernel.
 */


#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>


static const size_t kBlockSize = 4096;
static const off_t kOffset = 4 * 4096;
	// of the block under test; the blocks before and after it are checked
static const size_t kGuardSize = 4096;

static int sFailures = 0;
static int sChecks = 0;
static const char* sTarget = "";

static uint8_t* sArea;
	// guard, block, guard
static uint8_t* sBuffer;
static uint8_t sWitness[256];
	// other memory of the process that must not change
static uint8_t sScratch[3 * 4096];


static void
check(bool condition, const char* variant, const char* what)
{
	sChecks++;
	printf("%s: %s, %s: %s\n", condition ? "PASS" : "FAIL", sTarget, variant,
		what);
	if (!condition)
		sFailures++;
}


static void
fill(uint8_t* buffer, size_t size, uint8_t seed)
{
	for (size_t i = 0; i < size; i++)
		buffer[i] = (uint8_t)(seed + i * 7 + (i >> 8));
}


static bool
filled_with(const uint8_t* buffer, size_t size, uint8_t seed)
{
	for (size_t i = 0; i < size; i++) {
		if (buffer[i] != (uint8_t)(seed + i * 7 + (i >> 8)))
			return false;
	}
	return true;
}


static bool
all_bytes(const uint8_t* buffer, size_t size, uint8_t value)
{
	for (size_t i = 0; i < size; i++) {
		if (buffer[i] != value)
			return false;
	}
	return true;
}


static bool
surroundings_intact()
{
	return all_bytes(sArea, kGuardSize, 0xa5)
		&& all_bytes(sBuffer + kBlockSize, kGuardSize, 0xa5)
		&& filled_with(sWitness, sizeof(sWitness), 0x33);
}


//! Puts known data into the three blocks around kOffset, with plain write().
static bool
prepare_blocks(int fd, uint8_t seed)
{
	fill(sScratch, kBlockSize, 0x11);
	fill(sScratch + kBlockSize, kBlockSize, seed);
	fill(sScratch + 2 * kBlockSize, kBlockSize, 0x22);
	return pwrite(fd, sScratch, sizeof(sScratch), kOffset - kBlockSize)
		== (ssize_t)sizeof(sScratch);
}


//! Reads the three blocks back with plain read() and compares.
static bool
blocks_are(int fd, uint8_t seed)
{
	memset(sScratch, 0, sizeof(sScratch));
	if (pread(fd, sScratch, sizeof(sScratch), kOffset - kBlockSize)
			!= (ssize_t)sizeof(sScratch)) {
		return false;
	}
	return filled_with(sScratch, kBlockSize, 0x11)
		&& filled_with(sScratch + kBlockSize, kBlockSize, seed)
		&& filled_with(sScratch + 2 * kBlockSize, kBlockSize, 0x22);
}


static ssize_t
do_io(int fd, bool write, bool positional, const struct iovec* vectors,
	int count)
{
	if (positional) {
		return write ? writev_pos(fd, kOffset, vectors, count)
			: readv_pos(fd, kOffset, vectors, count);
	}

	if (lseek(fd, kOffset, SEEK_SET) != kOffset)
		return -1;
	return write ? writev(fd, vectors, count) : readv(fd, vectors, count);
}


/*!	One list of vectors, read and written, with and without a position.
	\a expected is the number of bytes the list transfers: 0 or kBlockSize.
*/
static void
test_list(int fd, const char* name, const struct iovec* vectors, int count,
	size_t expected, uint8_t seed)
{
	char variant[128];

	for (int positional = 1; positional >= 0; positional--) {
		// read
		snprintf(variant, sizeof(variant), "%s, %s", name,
			positional ? "readv_pos()" : "readv()");
		bool prepared = prepare_blocks(fd, seed);
		check(prepared, variant, "blocks prepared");
		memset(sBuffer, 0, kBlockSize);
		off_t before = lseek(fd, 12345, SEEK_SET);

		errno = 0;
		ssize_t bytes = do_io(fd, false, positional, vectors, count);
		check(bytes == (ssize_t)expected, variant, "return value");
		if (bytes != (ssize_t)expected)
			printf("  returned %ld, errno %d\n", (long)bytes, errno);
		if (expected > 0) {
			check(filled_with(sBuffer, kBlockSize, seed), variant,
				"the data of the block is in the buffer");
		} else {
			check(all_bytes(sBuffer, kBlockSize, 0), variant,
				"the buffer is unchanged");
		}
		check(surroundings_intact(), variant,
			"memory around the buffer is unchanged");
		off_t position = lseek(fd, 0, SEEK_CUR);
		check(position == (positional ? before : kOffset + (off_t)expected),
			variant, "file position");

		// write
		snprintf(variant, sizeof(variant), "%s, %s", name,
			positional ? "writev_pos()" : "writev()");
		prepared = prepare_blocks(fd, 0x44);
		check(prepared, variant, "blocks prepared");
		fill(sBuffer, kBlockSize, seed + 1);
		before = lseek(fd, 12345, SEEK_SET);

		errno = 0;
		bytes = do_io(fd, true, positional, vectors, count);
		check(bytes == (ssize_t)expected, variant, "return value");
		if (bytes != (ssize_t)expected)
			printf("  returned %ld, errno %d\n", (long)bytes, errno);
		check(filled_with(sBuffer, kBlockSize, seed + 1), variant,
			"the buffer is unchanged");
		check(surroundings_intact(), variant,
			"memory around the buffer is unchanged");
		position = lseek(fd, 0, SEEK_CUR);
		check(position == (positional ? before : kOffset + (off_t)expected),
			variant, "file position");
		check(blocks_are(fd, expected > 0 ? seed + 1 : 0x44), variant,
			expected > 0
				? "the block has the data, its neighbours are unchanged"
				: "nothing was written");
	}
}


static void
test_target(const char* path, const char* target, int openMode)
{
	sTarget = target;

	int fd = open(path, openMode, 0644);
	if (fd < 0) {
		printf("FAIL: %s: open %s: %s\n", target, path, strerror(errno));
		sFailures++;
		return;
	}

	// Bases for the empty vectors: NULL, and two values that are not
	// addresses of the program, one below and one above everything it can
	// have mapped. Nothing is transferred to or from an empty vector.
	void* const kLow = (void*)(uintptr_t)16;
	void* const kHigh = (void*)(~(uintptr_t)0 - 0xffff);

	struct iovec vectors[4];

	// lists without an empty vector, for comparison
	vectors[0].iov_base = sBuffer;
	vectors[0].iov_len = kBlockSize;
	test_list(fd, "one vector", vectors, 1, kBlockSize, 0x50);

	vectors[0].iov_base = sBuffer;
	vectors[0].iov_len = 1000;
	vectors[1].iov_base = sBuffer + 1000;
	vectors[1].iov_len = kBlockSize - 1000;
	test_list(fd, "two vectors", vectors, 2, kBlockSize, 0x58);

	// an empty first vector
	vectors[0].iov_base = NULL;
	vectors[0].iov_len = 0;
	vectors[1].iov_base = sBuffer;
	vectors[1].iov_len = kBlockSize;
	test_list(fd, "{ NULL, 0 } first", vectors, 2, kBlockSize, 0x60);

	vectors[0].iov_base = kLow;
	test_list(fd, "{ low value, 0 } first", vectors, 2, kBlockSize, 0x68);

	vectors[0].iov_base = kHigh;
	test_list(fd, "{ high value, 0 } first", vectors, 2, kBlockSize, 0x70);

	// empty vectors first, between and last
	vectors[0].iov_base = kHigh;
	vectors[0].iov_len = 0;
	vectors[1].iov_base = sBuffer;
	vectors[1].iov_len = 1000;
	vectors[2].iov_base = NULL;
	vectors[2].iov_len = 0;
	vectors[3].iov_base = sBuffer + 1000;
	vectors[3].iov_len = kBlockSize - 1000;
	test_list(fd, "empty first and between", vectors, 4, kBlockSize, 0x78);

	vectors[0].iov_base = sBuffer;
	vectors[0].iov_len = kBlockSize;
	vectors[1].iov_base = kHigh;
	vectors[1].iov_len = 0;
	vectors[2].iov_base = kLow;
	vectors[2].iov_len = 0;
	test_list(fd, "empty last", vectors, 3, kBlockSize, 0x80);

	// a buffer with a length of 0 before the buffer with the data
	vectors[0].iov_base = sBuffer + kBlockSize;
	vectors[0].iov_len = 0;
	vectors[1].iov_base = sBuffer;
	vectors[1].iov_len = kBlockSize;
	test_list(fd, "{ buffer, 0 } first", vectors, 2, kBlockSize, 0x88);

	// only empty vectors
	vectors[0].iov_base = NULL;
	vectors[0].iov_len = 0;
	vectors[1].iov_base = kHigh;
	vectors[1].iov_len = 0;
	vectors[2].iov_base = kLow;
	vectors[2].iov_len = 0;
	test_list(fd, "only empty vectors", vectors, 3, 0, 0x90);

	close(fd);
}


int
main(int argc, char** argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: %s <raw device> <file>\n"
			"The first 64 KiB of both are overwritten.\n", argv[0]);
		return 2;
	}

	sArea = (uint8_t*)mmap(NULL, 2 * kGuardSize + kBlockSize,
		PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (sArea == MAP_FAILED) {
		perror("mmap");
		return 2;
	}
	memset(sArea, 0xa5, 2 * kGuardSize + kBlockSize);
	sBuffer = sArea + kGuardSize;
	fill(sWitness, sizeof(sWitness), 0x33);

	test_target(argv[1], "raw device", O_RDWR);
	test_target(argv[2], "file", O_RDWR | O_CREAT | O_TRUNC);

	printf("%d checks, %d failed\n", sChecks, sFailures);
	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}
