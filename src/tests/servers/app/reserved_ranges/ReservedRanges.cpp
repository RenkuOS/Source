/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Regression test: ServerMemoryAllocator reserves 128 MB of address space
	for an area it clones, and has to give it back with the area. If it does
	not, the kernel walks past all ranges left behind to find the next one,
	and each bitmap takes longer to create than the one before.

	The class is used in two places, which are checked and reported apart:
	- server: app_server clones the area of a BBitmap made over an area of the
	  application. The clone is looked up in app_server's list of areas.
	- client: libbe clones the area of an ordinary BBitmap into the application.
	  All bitmaps of an application normally share one area, which grows, and
	  stays as libbe itself keeps some small bitmaps in it for menus. Only if
	  it cannot grow, a bitmap gets an area of its own, that goes with it. The
	  test puts an area behind the shared one to have that happen each time.

	Each check creates and deletes one bitmap at a time and looks at where the
	clone is. A range left behind puts the next clone a multiple of 128 MB
	higher, to the byte. Without one, it is at the same address again (range
	given back) or at a random page (nothing reserved), so just being higher
	doesn't tell anything.

	Exits with 0 if no ranges are lost, 1 if there are in either place or
	app_server hangs, and 2 if a check could not be done and none failed.
	An app_server that has used up its address space (about 10 hours of video
	in a browser) can pass by mistake: restart it before the test.
*/


#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>
#include <Roster.h>


enum {
	PASSED = 0,
	FAILED = 1,
	CANNOT_RUN = 2
};

static const addr_t kReservedSize = 128 * 1024 * 1024;
	// as in ServerMemoryAllocator.cpp
static const int32 kRounds = 32;
	// an unfixed app_server keeps 4 GB of address space reserved for these,
	// but no memory other than a few kB in the kernel
static const bigtime_t kTimeout = 40000000;
	// The test takes less than a second. Even a Raspberry Pi with an
	// app_server that needs 100 ms for each bitmap is done after 10.

// 61 pages: more than the 32 of a new shared area, so that the bitmap cannot
// fit in there, and an unusual size, to find the clone by
static const BRect kBounds(0, 0, 1023, 60);
static const size_t kAreaSize = 1024 * 4 * 61;

static team_id sServerTeam;
static area_id sArea;
static area_id sLastClone;
static bool sConnected = false;


static status_t
watchdog(void*)
{
	snooze(kTimeout);
	printf("app_server did not answer within %d s\n%s\n",
		(int)(kTimeout / 1000000), sConnected ? "FAIL" : "CANNOT RUN");
	fflush(stdout);
	_exit(sConnected ? FAILED : CANNOT_RUN);
	return B_OK;
}


/*!	Returns the address of app_server's clone of a bitmap's area, or 0. */
static addr_t
server_clone_address()
{
	BBitmap bitmap(sArea, 0, kBounds, 0, B_RGBA32);
	if (bitmap.InitCheck() != B_OK) {
		printf("server: cannot create a bitmap over an area: %s\n",
			strerror(bitmap.InitCheck()));
		return 0;
	}

	addr_t address = 0;
	int32 found = 0;
	area_info info;
	ssize_t cookie = 0;
	while (get_next_area_info(sServerTeam, &cookie, &info) == B_OK) {
		if (info.size == kAreaSize && strcmp(info.name, "server_memory") == 0) {
			address = (addr_t)info.address;
			found++;
		}
	}
	if (found != 1) {
		printf("server: found %d clones in app_server instead of 1\n",
			(int)found);
		return 0;
	}
	return address;
}


/*!	Puts an area right behind our clone of the area shared by all bitmaps, so
	that app_server cannot enlarge it. Returns the new area, or an error.
*/
static area_id
block_shared_area()
{
	// small enough for the free space there is in the shared area
	BBitmap bitmap(BRect(0, 0, 7, 7), 0, B_RGBA32);
	area_info info;
	status_t status = bitmap.InitCheck();
	if (status == B_OK)
		status = get_area_info(bitmap.Area(), &info);
	if (status != B_OK)
		return status;

	sLastClone = info.area;
	void* address = (uint8*)info.address + info.size;
	return create_area("ReservedRanges blocker", &address, B_EXACT_ADDRESS,
		B_PAGE_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
}


/*!	Returns the address of our clone of a bitmap's area, or 0. */
static addr_t
client_clone_address()
{
	BBitmap bitmap(kBounds, 0, B_RGBA32);
	area_info info;
	status_t status = bitmap.InitCheck();
	if (status == B_OK)
		status = get_area_info(bitmap.Area(), &info);
	if (status != B_OK) {
		printf("client: cannot create a bitmap: %s\n", strerror(status));
		return 0;
	}
	if (info.area == sLastClone) {
		printf("client: the bitmap did not get an area of its own\n");
		return 0;
	}
	sLastClone = info.area;
	return (addr_t)info.address;
}


static int
check(const char* name, addr_t (*cloneAddress)())
{
	const addr_t first = cloneAddress();
	addr_t last = first;
	int32 lost = 0;
	for (int32 i = 1; i < kRounds && last != 0; i++) {
		const addr_t address = cloneAddress();
		if (address > last && (address - last) % kReservedSize == 0)
			lost++;
		last = address;
	}
	if (last == 0) {
		printf("%s: CANNOT RUN\n", name);
		return CANNOT_RUN;
	}

	// Another area in the way can hide a few, but nothing adds any.
	const bool failed = lost > kRounds / 4;
	printf("%s: %d of %d bitmaps left a reserved range behind, first clone at "
		"%#" B_PRIxADDR ", last at %#" B_PRIxADDR ": %s\n", name, (int)lost,
		(int)kRounds - 1, first, last, failed ? "FAIL" : "PASS");
	return failed ? FAILED : PASSED;
}


static int
run()
{
	status_t status;
	BApplication app("application/x-vnd.Renku-ReservedRanges", &status);
	if (status != B_OK) {
		printf("cannot connect to app_server: %s\n", strerror(status));
		return CANNOT_RUN;
	}
	sConnected = true;

	sServerTeam = be_roster->TeamFor("application/x-vnd.Haiku-app_server");
	if (sServerTeam < 0) {
		printf("cannot find the team of app_server\n");
		return CANNOT_RUN;
	}

	void* address;
	sArea = create_area("ReservedRanges", &address, B_ANY_ADDRESS, kAreaSize,
		B_NO_LOCK, B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
	if (sArea < 0) {
		printf("cannot create an area: %s\n", strerror(sArea));
		return CANNOT_RUN;
	}

	const int server = check("server", &server_clone_address);
	delete_area(sArea);

	const area_id blocker = block_shared_area();
	if (blocker < 0) {
		printf("client: cannot block the shared area: %s\n",
			strerror(blocker));
	}
	const int client = blocker < 0
		? CANNOT_RUN : check("client", &client_clone_address);
	delete_area(blocker);

	if (server == FAILED || client == FAILED)
		return FAILED;
	return server == PASSED && client == PASSED ? PASSED : CANNOT_RUN;
}


int
main()
{
	resume_thread(spawn_thread(watchdog, "watchdog", B_NORMAL_PRIORITY, NULL));

	const int result = run();
	printf("%s\n", result == PASSED ? "PASS"
		: result == FAILED ? "FAIL" : "CANNOT RUN");
	return result;
}
