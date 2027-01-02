/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file font_memory_request_test.cpp
	\brief Tests that app_server refuses incomplete requests to load a font
		from memory, and ranges outside of the memory.

	The memory has no font in it, so that app_server never loads one: without
	the fix, it uses whatever is on its stack in place of the missing values.

	With the argument --malformed, it also leaves out the area. Without the
	fix, app_server then clones any area, so do that only in a virtual machine.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <OS.h>

#include <AppServerLink.h>
#include <ServerProtocol.h>


static area_id sArea;
static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 30 s\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


//!	Sends only the first \a count values of the request.
static void
check(const char* name, int32 count, size_t size, size_t offset,
	status_t expected)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_ADD_FONT_MEMORY);
	if (count > 0)
		link.Attach<int32>(sArea);
	if (count > 1)
		link.Attach<size_t>(size);
	if (count > 2)
		link.Attach<size_t>(offset);
	if (count > 3)
		link.Attach<uint16>(0);
	if (count > 4)
		link.Attach<uint16>(0);

	int32 code;
	status_t status = link.FlushWithReply(code);
	if (status != B_OK) {
		printf("CANNOT RUN: no reply: %s\n", strerror(status));
		_exit(2);
	}

	printf("%s: %s: %s\n", code == expected ? "PASS" : "FAIL", name,
		strerror(code));
	fflush(stdout);
	if (code != expected)
		sFailures++;
}


int
main(int argc, char** argv)
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-FontMemoryRequest", &status);
	if (status != B_OK) {
		printf("CANNOT RUN: cannot connect to app_server\n");
		return 2;
	}

	void* address;
	sArea = create_area("no font", &address, B_ANY_ADDRESS, B_PAGE_SIZE,
		B_NO_LOCK, B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (sArea < 0) {
		printf("CANNOT RUN: cannot create an area\n");
		return 2;
	}

	// This one gets as far as FreeType, so the area is fine.
	check("complete, but not a font", 5, B_PAGE_SIZE, 0, B_ERROR);

	check("no instance", 4, B_PAGE_SIZE, 0, B_BAD_VALUE);
	check("no index", 3, B_PAGE_SIZE, 0, B_BAD_VALUE);
	check("no offset", 2, B_PAGE_SIZE, 0, B_BAD_VALUE);
	check("no size", 1, 0, 0, B_BAD_VALUE);
	if (argc > 1 && strcmp(argv[1], "--malformed") == 0)
		check("no area", 0, 0, 0, B_BAD_VALUE);

	check("offset after the end", 5, 0, B_PAGE_SIZE + 1, B_BAD_DATA);
	check("size after the end", 5, B_PAGE_SIZE, 1, B_BAD_DATA);
	check("size and offset overflow", 5, ~(size_t)0, 2, B_BAD_DATA);

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
