/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	BBufferIO::ReadAt() past the end of the stream must read nothing, and
	not copy from outside its buffer (Haiku ticket #20559, where it crashed
	RAWTranslator on 32-bit x86).
*/


#include <BufferIO.h>
#include <DataIO.h>

#include <stdio.h>
#include <string.h>


static int sFailures = 0;


static void
check(const char* name, bool ok)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok)
		sFailures++;
}


int
main()
{
	// before the fix, the test may crash
	setvbuf(stdout, NULL, _IONBF, 0);

	char data[1000];
	for (size_t i = 0; i < sizeof(data); i++)
		data[i] = (char)('a' + i % 26);
	BMemoryIO stream(data, sizeof(data));
	BBufferIO buffered(&stream, 256, false);

	char buffer[16];

	// fill the buffer from the start of the stream
	ssize_t bytes = buffered.ReadAt(0, buffer, sizeof(buffer));
	check("read at the start", bytes == (ssize_t)sizeof(buffer)
		&& memcmp(buffer, data, sizeof(buffer)) == 0);

	// as in the ticket: an offset of 2 GB, far behind the buffer
	memset(buffer, 0x55, sizeof(buffer));
	bytes = buffered.ReadAt(0x803f2ebd, buffer, sizeof(buffer));
	printf("  ReadAt(0x803f2ebd) returned %zd\n", bytes);
	check("read 2 GB past the end reads nothing", bytes == 0);

	// just past the end of the stream
	bytes = buffered.ReadAt(sizeof(data) + 100, buffer, sizeof(buffer));
	printf("  ReadAt(end + 100) returned %zd\n", bytes);
	check("read behind the end reads nothing", bytes == 0);

	// the buffer must still work afterwards
	bytes = buffered.ReadAt(990, buffer, sizeof(buffer));
	check("read across the end is short", bytes == 10
		&& memcmp(buffer, data + 990, 10) == 0);
	bytes = buffered.ReadAt(300, buffer, sizeof(buffer));
	check("read in the middle", bytes == (ssize_t)sizeof(buffer)
		&& memcmp(buffer, data + 300, sizeof(buffer)) == 0);

	// reading through the stream position
	buffered.Seek(sizeof(data) * 4, SEEK_SET);
	bytes = buffered.Read(buffer, sizeof(buffer));
	check("Read() past the end reads nothing", bytes == 0);

	printf("%d failures\n", sFailures);
	return sFailures != 0;
}
