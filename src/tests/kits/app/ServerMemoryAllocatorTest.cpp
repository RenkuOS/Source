/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	ServerMemoryAllocatorTest: clones an area with
	BPrivate::ServerMemoryAllocator::AddArea() the way BApplication does for
	the app_server's shared read-only memory, and checks the clone's
	protection.

	When AddArea() is asked for a read-only mapping, the clone must not be
	writable: the shared area holds the system colors, which no application
	may change. The bug this guards against passed the read-only flag as the
	size argument, so the area was cloned writable.
*/


#include <ServerMemoryAllocator.h>

#include <OS.h>

#include <stdio.h>
#include <string.h>


static int sFailures;


static void
check(bool ok, const char* what)
{
	if (!ok) {
		printf("FAIL: %s\n", what);
		sFailures++;
	}
}


/*!	Creates a read-write, cloneable area to stand in for the one the
	app_server creates, maps it with AddArea() and returns the protection
	of the resulting clone.
*/
static bool
clone_protection(bool readOnly, uint32& _protection)
{
	void* serverBase = NULL;
	area_id serverArea = create_area("test server area", &serverBase,
		B_ANY_ADDRESS, B_PAGE_SIZE, B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (serverArea < B_OK) {
		printf("FAIL: create_area: %s\n", strerror(serverArea));
		sFailures++;
		return false;
	}

	BPrivate::ServerMemoryAllocator allocator;
	area_id localArea;
	uint8* base;
	status_t status = allocator.AddArea(serverArea, localArea, base,
		B_PAGE_SIZE, readOnly);
	if (status != B_OK) {
		printf("FAIL: AddArea(readOnly=%d): %s\n", readOnly, strerror(status));
		sFailures++;
		delete_area(serverArea);
		return false;
	}

	area_info info;
	status = get_area_info(localArea, &info);
	check(status == B_OK, "get_area_info of clone");
	_protection = info.protection;

	allocator.RemoveArea(serverArea);
	delete_area(serverArea);
	return status == B_OK;
}


int
main()
{
	uint32 protection;

	if (clone_protection(true, protection)) {
		check((protection & B_READ_AREA) != 0, "read-only clone is readable");
		check((protection & B_WRITE_AREA) == 0,
			"read-only clone is NOT writable");
	}

	if (clone_protection(false, protection)) {
		check((protection & B_WRITE_AREA) != 0,
			"read-write clone is writable");
	}

	printf("ServerMemoryAllocatorTest: %s\n",
		sFailures == 0 ? "PASS" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
