/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Compares the reads and seeks of StreamBuffer with the bytes of the stream
// behind it.

#include <DataIO.h>

#include <stdio.h>

#include "StreamBuffer.h"


static const size_t kBufferSize = 2048;
static const off_t kStreamSize = 20000;

static int sFailures = 0;


static uint8
byte_at(off_t position)
{
	return (uint8)(position * 7 + position / 256);
}


static void
check(bool condition, const char* what, off_t offset)
{
	if (!condition) {
		printf("FAIL %s (%d)\n", what, (int)offset);
		sFailures++;
	}
}


static void
test_seek(BPositionIO& stream, off_t offset)
{
	const off_t kStart = 8000;
	stream.Seek(0, SEEK_SET);
	StreamBuffer buffer(&stream, kBufferSize);

	// 100 bytes read, 1948 left in the buffer
	uint8 data[100];
	buffer.Seek(kStart, SEEK_SET);
	check(buffer.Read(data, sizeof(data)) == (ssize_t)sizeof(data),
		"read before seek", offset);

	off_t expected = kStart + sizeof(data) + offset;
	check(buffer.Seek(offset, SEEK_CUR) == expected, "seek result", offset);
	check(buffer.Position() == expected, "position after seek", offset);
	check(buffer.Read(data, 1) == 1 && data[0] == byte_at(expected),
		"byte after seek", offset);
}


int
main()
{
	BMallocIO stream;
	for (off_t i = 0; i < kStreamSize; i++) {
		uint8 value = byte_at(i);
		stream.Write(&value, 1);
	}

	// within the buffer, at both of its ends, and outside
	const off_t kOffsets[] = {0, 1, 1947, 1948, 1949, 5000, -1, -100, -101,
		-3000};
	for (size_t i = 0; i < sizeof(kOffsets) / sizeof(kOffsets[0]); i++)
		test_seek(stream, kOffsets[i]);

	// a read past the end gives the bytes up to the end, then 0
	stream.Seek(0, SEEK_SET);
	StreamBuffer buffer(&stream, kBufferSize);
	uint8 data[100];
	buffer.Seek(kStreamSize - 40, SEEK_SET);
	check(buffer.Read(data, sizeof(data)) == 40, "read past the end", 40);
	check(data[39] == byte_at(kStreamSize - 1), "last byte", 39);
	check(buffer.Read(data, sizeof(data)) == 0, "read at the end", 0);

	printf(sFailures == 0 ? "all tests passed\n" : "tests failed\n");
	return sFailures == 0 ? 0 : 1;
}
