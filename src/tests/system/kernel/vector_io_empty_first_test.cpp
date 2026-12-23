/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * readv() and writev() with empty vectors in the list, in particular as the
 * first element: the empty vectors are passed over, whatever their base is,
 * and the data goes to and comes from the buffers of the other vectors. A
 * vector with a length and a NULL base makes the call fail with EFAULT, and
 * nothing is transferred.
 *
 * usage: vector_io_empty_first_test <raw device> <file>
 *
 * The lists are tried on a raw device (a node without a file cache), on a
 * regular file and on UDP, TCP and UNIX sockets over the loopback interface.
 * The first 64 KiB of the device and of the file are overwritten: use a
 * scratch disk.
 *
 * Needs a kernel that keeps empty vectors out of vectored device I/O and
 * refuses vectors with a length and a NULL base. Do not run it on an older
 * kernel.
 */


#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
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


/*!	A vector with a length and a NULL base, first, between and last: the
	call fails with EFAULT, the buffers and the blocks stay as they are.
*/
static void
test_null_with_length(int fd)
{
	static const char* const kPlaces[3] = { "first", "between", "last" };
	char variant[128];

	for (int place = 0; place < 3; place++) {
		struct iovec vectors[3];
		int index = 0;
		for (int i = 0; i < 3; i++) {
			if (i == place) {
				vectors[i].iov_base = NULL;
				vectors[i].iov_len = 512;
			} else {
				vectors[i].iov_base = sBuffer + index * 2048;
				vectors[i].iov_len = 2048;
				index++;
			}
		}

		for (int positional = 1; positional >= 0; positional--) {
			for (int write = 0; write < 2; write++) {
				snprintf(variant, sizeof(variant),
					"{ NULL, 512 } %s, %s%s", kPlaces[place],
					write ? "writev" : "readv", positional ? "_pos()" : "()");
				bool prepared = prepare_blocks(fd, 0x44);
				check(prepared, variant, "blocks prepared");
				fill(sBuffer, kBlockSize, 0x99);

				errno = 0;
				ssize_t bytes = do_io(fd, write, positional, vectors, 3);
				check(bytes == -1 && errno == EFAULT, variant,
					"fails with EFAULT");
				if (bytes != -1 || errno != EFAULT)
					printf("  returned %ld, errno %d\n", (long)bytes, errno);
				check(filled_with(sBuffer, kBlockSize, 0x99), variant,
					"the buffer is unchanged");
				check(surroundings_intact(), variant,
					"memory around the buffer is unchanged");
				check(blocks_are(fd, 0x44), variant, "nothing was written");
			}
		}
	}
}


/*!	A list that is longer than what is left: \a available bytes before the
	end, at \a offset. With \a mustBeShort the read has to return what is
	there; otherwise it may also fail (the end of a device), but it must
	not put more than that into the buffers.
*/
static void
test_short_read(int fd, off_t offset, size_t available, bool mustBeShort)
{
	char variant[128];
	uint8_t* expected = (uint8_t*)malloc(available);
	if (expected == NULL
		|| pread(fd, expected, available, offset) != (ssize_t)available) {
		check(false, "short read", "reading the end with read_pos()");
		free(expected);
		return;
	}

	struct iovec vectors[4];
	vectors[0].iov_base = (void*)(~(uintptr_t)0 - 0xffff);
	vectors[0].iov_len = 0;
	vectors[1].iov_base = sBuffer;
	vectors[1].iov_len = 600;
	vectors[2].iov_base = NULL;
	vectors[2].iov_len = 0;
	vectors[3].iov_base = sBuffer + 600;
	vectors[3].iov_len = kBlockSize - 600;

	for (int positional = 1; positional >= 0; positional--) {
		snprintf(variant, sizeof(variant), "%d bytes before the end, %s",
			(int)available, positional ? "readv_pos()" : "readv()");
		memset(sBuffer, 0xee, kBlockSize);

		errno = 0;
		ssize_t bytes;
		if (positional)
			bytes = readv_pos(fd, offset, vectors, 4);
		else if (lseek(fd, offset, SEEK_SET) == offset)
			bytes = readv(fd, vectors, 4);
		else
			bytes = -2;
		printf("  %s, %s: returned %ld, errno %d\n", sTarget, variant,
			(long)bytes, errno);

		if (mustBeShort) {
			check(bytes == (ssize_t)available, variant, "return value");
			check(bytes == (ssize_t)available
					&& memcmp(sBuffer, expected, available) == 0, variant,
				"the bytes before the end are in the buffers");
		} else {
			// A device may return fewer bytes or fail: the per-vector loop
			// of readv() returns what the vectors before the failing one
			// got, a single request fails as a whole.
			check(bytes == -1 || (bytes > 0 && bytes <= (ssize_t)available),
				variant, "fails or returns no more than there is");
			check(bytes <= 0 || (bytes <= (ssize_t)available
					&& memcmp(sBuffer, expected, bytes) == 0), variant,
				"what it returns are the bytes before the end");
		}
		size_t used = bytes > 0 ? (size_t)bytes : 0;
		if (used > kBlockSize)
			used = kBlockSize;
		check(all_bytes(sBuffer + used, kBlockSize - used, 0xee), variant,
			"the rest of the buffers is unchanged");
		check(surroundings_intact(), variant,
			"memory around the buffer is unchanged");
	}

	free(expected);
}


static void
test_target(const char* path, const char* target, int openMode, bool isFile)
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

	// a single empty vector
	vectors[0].iov_base = kHigh;
	vectors[0].iov_len = 0;
	test_list(fd, "one { high value, 0 }", vectors, 1, 0, 0x98);

	test_null_with_length(fd);

	// the end: of the file after the three blocks, of the device wherever
	// it is
	prepare_blocks(fd, 0x44);
	off_t end = lseek(fd, 0, SEEK_END);
	if (isFile) {
		check(end == kOffset + 2 * (off_t)kBlockSize, "short read",
			"size of the file");
		test_short_read(fd, end - 1000, 1000, true);
	} else if (end >= 16 * (off_t)kBlockSize)
		test_short_read(fd, end - 2048, 2048, false);
	else
		printf("%s: size %lld, no read at the end\n", target, (long long)end);

	close(fd);
}


// #pragma mark - sockets


enum {
	SOCKETS_UDP,
	SOCKETS_TCP,
	SOCKETS_UNIX
};


static bool
socket_pair(int kind, int sockets[2])
{
	struct timeval timeout = { 3, 0 };
	sockets[0] = sockets[1] = -1;

	if (kind == SOCKETS_UNIX) {
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0)
			return false;
	} else {
		int type = kind == SOCKETS_UDP ? SOCK_DGRAM : SOCK_STREAM;
		struct sockaddr_in address[2];
		socklen_t length = sizeof(address[0]);
		int first = socket(AF_INET, type, 0);
		int second = socket(AF_INET, type, 0);
		if (first < 0 || second < 0)
			return false;

		memset(address, 0, sizeof(address));
		address[0].sin_family = address[1].sin_family = AF_INET;
		address[0].sin_addr.s_addr = address[1].sin_addr.s_addr
			= htonl(INADDR_LOOPBACK);
		if (bind(first, (struct sockaddr*)&address[0], length) != 0
			|| getsockname(first, (struct sockaddr*)&address[0], &length)
				!= 0) {
			return false;
		}

		if (kind == SOCKETS_UDP) {
			if (bind(second, (struct sockaddr*)&address[1], length) != 0
				|| getsockname(second, (struct sockaddr*)&address[1],
					&length) != 0
				|| connect(second, (struct sockaddr*)&address[0], length)
					!= 0
				|| connect(first, (struct sockaddr*)&address[1], length)
					!= 0) {
				return false;
			}
			sockets[0] = first;
			sockets[1] = second;
		} else {
			if (listen(first, 1) != 0
				|| connect(second, (struct sockaddr*)&address[0], length)
					!= 0) {
				return false;
			}
			sockets[0] = second;
			sockets[1] = accept(first, NULL, NULL);
			close(first);
			if (sockets[1] < 0)
				return false;
		}
	}

	for (int i = 0; i < 2; i++) {
		setsockopt(sockets[i], SOL_SOCKET, SO_RCVTIMEO, &timeout,
			sizeof(timeout));
		setsockopt(sockets[i], SOL_SOCKET, SO_SNDTIMEO, &timeout,
			sizeof(timeout));
	}
	return true;
}


//! Receives exactly \a size bytes, in one piece or, on a stream, in several.
static bool
receives(int socket, bool stream, const char* data, size_t size)
{
	char buffer[64];
	size_t received = 0;
	do {
		ssize_t bytes = recv(socket, buffer + received,
			sizeof(buffer) - received, 0);
		if (bytes < 0 || (bytes == 0 && size != 0))
			return false;
		received += bytes;
	} while (stream && received < size);

	return received == size && memcmp(buffer, data, size) == 0;
}


struct socket_buffers {
	uint8_t	guard1[16];
	char	first[5];
	uint8_t	guard2[16];
	char	second[6];
	uint8_t	guard3[16];
};


static void
reset_buffers(socket_buffers& buffers)
{
	memset(&buffers, 0xa5, sizeof(buffers));
	memset(buffers.first, '-', sizeof(buffers.first));
	memset(buffers.second, '-', sizeof(buffers.second));
}


static bool
guards_intact(const socket_buffers& buffers)
{
	return all_bytes(buffers.guard1, sizeof(buffers.guard1), 0xa5)
		&& all_bytes(buffers.guard2, sizeof(buffers.guard2), 0xa5)
		&& all_bytes(buffers.guard3, sizeof(buffers.guard3), 0xa5)
		&& filled_with(sWitness, sizeof(sWitness), 0x33);
}


/*!	Builds { "hello", 5 }, { "world!", 6 } (or the two receive buffers) with
	\a extra at index \a place.
*/
static void
build_list(struct iovec* vectors, int place, const struct iovec& extra,
	socket_buffers* buffers)
{
	int index = 0;
	for (int i = 0; i < 3; i++) {
		if (i == place) {
			vectors[i] = extra;
			continue;
		}
		if (buffers != NULL) {
			vectors[i].iov_base = index == 0 ? buffers->first : buffers->second;
		} else
			vectors[i].iov_base = (void*)(index == 0 ? "hello" : "world!");
		vectors[i].iov_len = index == 0 ? 5 : 6;
		index++;
	}
}


static void
test_sockets(int kind, const char* target)
{
	sTarget = target;
	bool stream = kind != SOCKETS_UDP;

	int sockets[2];
	if (!socket_pair(kind, sockets)) {
		check(false, "setup", "a connected pair of sockets");
		return;
	}

	static const char* const kPlaces[3] = { "first", "between", "last" };
	static const char* const kBases[4]
		= { "NULL", "low value", "high value", "buffer" };
	void* bases[4];
	char byte = 0;
	bases[0] = NULL;
	bases[1] = (void*)(uintptr_t)16;
	bases[2] = (void*)(~(uintptr_t)0 - 0xffff);
	bases[3] = &byte;

	char variant[128];
	struct iovec vectors[3];
	struct iovec extra;
	socket_buffers buffers;

	for (int place = 0; place < 3; place++) {
		// an empty vector among two with data
		for (int base = 0; base < 4; base++) {
			extra.iov_base = bases[base];
			extra.iov_len = 0;

			snprintf(variant, sizeof(variant), "{ %s, 0 } %s, writev()",
				kBases[base], kPlaces[place]);
			build_list(vectors, place, extra, NULL);
			errno = 0;
			ssize_t bytes = writev(sockets[0], vectors, 3);
			check(bytes == 11, variant, "return value");
			if (bytes != 11)
				printf("  returned %ld, errno %d\n", (long)bytes, errno);
			check(receives(sockets[1], stream, "helloworld!", 11), variant,
				"the data arrives");

			snprintf(variant, sizeof(variant), "{ %s, 0 } %s, readv()",
				kBases[base], kPlaces[place]);
			reset_buffers(buffers);
			build_list(vectors, place, extra, &buffers);
			bool sent = send(sockets[0], "helloworld!", 11, 0) == 11;
			check(sent, variant, "data sent");
			errno = 0;
			bytes = readv(sockets[1], vectors, 3);
			if (stream && bytes > 0 && bytes < 11) {
				// the rest of the stream; the list has no room for more
				ssize_t more = recv(sockets[1], (bytes < 5 ? buffers.first
						: buffers.second) + (bytes < 5 ? bytes : bytes - 5),
					bytes < 5 ? 5 - bytes : 11 - bytes, 0);
				if (more > 0)
					bytes += more;
				if (bytes >= 5 && bytes < 11) {
					more = recv(sockets[1], buffers.second + bytes - 5,
						11 - bytes, 0);
					if (more > 0)
						bytes += more;
				}
			}
			check(bytes == 11, variant, "return value");
			if (bytes != 11)
				printf("  returned %ld, errno %d\n", (long)bytes, errno);
			check(memcmp(buffers.first, "hello", 5) == 0
					&& memcmp(buffers.second, "world!", 6) == 0, variant,
				"the data is in the buffers");
			check(guards_intact(buffers), variant,
				"memory around the buffers is unchanged");
		}

		// a vector with a length and a NULL base
		extra.iov_base = NULL;
		extra.iov_len = 4;

		snprintf(variant, sizeof(variant), "{ NULL, 4 } %s, writev()",
			kPlaces[place]);
		build_list(vectors, place, extra, NULL);
		errno = 0;
		ssize_t bytes = writev(sockets[0], vectors, 3);
		check(bytes == -1 && errno == EFAULT, variant, "fails with EFAULT");
		if (bytes != -1 || errno != EFAULT)
			printf("  returned %ld, errno %d\n", (long)bytes, errno);
		bool sent = send(sockets[0], "M", 1, 0) == 1;
		check(sent && receives(sockets[1], false, "M", 1), variant,
			"nothing was sent: the next byte to arrive is the one sent after");

		snprintf(variant, sizeof(variant), "{ NULL, 4 } %s, readv()",
			kPlaces[place]);
		reset_buffers(buffers);
		build_list(vectors, place, extra, &buffers);
		sent = send(sockets[0], "helloworld!", 11, 0) == 11;
		check(sent, variant, "data sent");
		errno = 0;
		bytes = readv(sockets[1], vectors, 3);
		check(bytes == -1 && errno == EFAULT, variant, "fails with EFAULT");
		if (bytes != -1 || errno != EFAULT)
			printf("  returned %ld, errno %d\n", (long)bytes, errno);
		check(memcmp(buffers.first, "-----", 5) == 0
				&& memcmp(buffers.second, "------", 6) == 0
				&& guards_intact(buffers), variant,
			"the buffers and the memory around them are unchanged");
		check(receives(sockets[1], stream, "helloworld!", 11), variant,
			"the data is still there to be received");
	}

	// less data than the list has room for
	snprintf(variant, sizeof(variant), "4 bytes for a longer list, readv()");
	reset_buffers(buffers);
	extra.iov_base = bases[2];
	extra.iov_len = 0;
	build_list(vectors, 0, extra, &buffers);
	bool sent = send(sockets[0], "abcd", 4, 0) == 4;
	check(sent, variant, "data sent");
	errno = 0;
	ssize_t bytes = readv(sockets[1], vectors, 3);
	check(bytes == 4, variant, "return value");
	if (bytes != 4)
		printf("  returned %ld, errno %d\n", (long)bytes, errno);
	check(memcmp(buffers.first, "abcd-", 5) == 0
			&& memcmp(buffers.second, "------", 6) == 0, variant,
		"the bytes are in the first buffer, the rest is unchanged");
	check(guards_intact(buffers), variant,
		"memory around the buffers is unchanged");

	if (kind == SOCKETS_UDP) {
		// A list that transfers nothing is still one datagram, with one
		// empty vector of any base as well.
		for (int base = 0; base < 4; base++) {
			snprintf(variant, sizeof(variant), "one { %s, 0 }, writev()",
				kBases[base]);
			vectors[0].iov_base = bases[base];
			vectors[0].iov_len = 0;
			errno = 0;
			bytes = writev(sockets[0], vectors, 1);
			check(bytes == 0, variant, "return value");
			if (bytes != 0)
				printf("  returned %ld, errno %d\n", (long)bytes, errno);
			check(receives(sockets[1], false, "", 0), variant,
				"an empty datagram arrives");
		}

		snprintf(variant, sizeof(variant), "three empty vectors, writev()");
		for (int i = 0; i < 3; i++) {
			vectors[i].iov_base = bases[i];
			vectors[i].iov_len = 0;
		}
		errno = 0;
		bytes = writev(sockets[0], vectors, 3);
		check(bytes == 0, variant, "return value");
		check(receives(sockets[1], false, "", 0), variant,
			"an empty datagram arrives");

		// and it is the only one: the next to arrive is the one sent now
		sent = send(sockets[0], "E", 1, 0) == 1;
		check(sent && receives(sockets[1], false, "E", 1), variant,
			"no other datagram arrived");
	}

	close(sockets[0]);
	close(sockets[1]);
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

	test_target(argv[1], "raw device", O_RDWR, false);
	test_target(argv[2], "file", O_RDWR | O_CREAT | O_TRUNC, true);
	test_sockets(SOCKETS_UDP, "UDP sockets");
	test_sockets(SOCKETS_TCP, "TCP sockets");
	test_sockets(SOCKETS_UNIX, "UNIX sockets");

	printf("%d checks, %d failed\n", sChecks, sFailures);
	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}
