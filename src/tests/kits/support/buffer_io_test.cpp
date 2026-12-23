/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

// Reads through a BBufferIO up to, at, and behind the end of its stream.

#include <BufferIO.h>

#include <stdio.h>


static int sFailures = 0;


static void
check(ssize_t bytesRead, ssize_t expected, const char* what)
{
	if (bytesRead != expected) {
		printf("FAIL %s: %d instead of %d\n", what, (int)bytesRead,
			(int)expected);
		sFailures++;
	}
}


int
main()
{
	char data[1000] = {};
	BMallocIO stream;
	stream.Write(data, sizeof(data));

	BBufferIO buffer(&stream, 512, false);
	check(buffer.ReadAt(900, data, 100), 100, "read up to the end");
	check(buffer.ReadAt(1000, data, 100), 0, "read at the end");
	check(buffer.ReadAt(960, data, 100), 40, "read over the end");
	check(buffer.ReadAt(1100, data, 100), 0, "read behind the end");
	check(buffer.ReadAt(0, data, 100), 100, "read at the start");

	printf(sFailures == 0 ? "all tests passed\n" : "tests failed\n");
	return sFailures == 0 ? 0 : 1;
}
