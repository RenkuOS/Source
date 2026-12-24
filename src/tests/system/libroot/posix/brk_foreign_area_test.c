/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	brk() and sbrk() must only resize the areas of the app image's data
	segment. An area that merely follows the program break, here one made with
	create_area(B_EXACT_ADDRESS), must be left alone: growing the break into it
	fails with ENOMEM, and shrinking the break neither shrinks nor deletes it.
	The break can't be moved below the end of the image's data either (Linux
	refuses a break below the end of bss in the same way).
*/


#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>
#include <image.h>


static const uintptr_t kLowMarker = 0x10ad10ad;
static const uintptr_t kHighMarker = 0x41604160;
static const uintptr_t kForeignMarker = 0xf0e1f0e1;

static int sFailures = 0;


static void
check(int ok, const char* what)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		sFailures++;
}


static addr_t
app_data_end(void)
{
	image_info info;
	int32 cookie = 0;

	while (get_next_image_info(0, &cookie, &info) == B_OK) {
		if (info.type == B_APP_IMAGE)
			return (addr_t)info.data + info.data_size;
	}
	return 0;
}


int
main(void)
{
	const size_t page = B_PAGE_SIZE;
	char what[160];
	addr_t dataEnd;
	uint8_t* start;
	uint8_t* oldBreak;
	uint8_t* programBreak;
	uintptr_t* lowMarker;
	uintptr_t* highMarker;
	void* foreignAddress;
	area_id foreign;
	area_info foreignInfo;
	int result;

	setvbuf(stdout, NULL, _IONBF, 0);

	dataEnd = app_data_end();
	if (dataEnd == 0) {
		printf("FAIL no app image\n");
		return 1;
	}

	/* Grow the break by two pages and mark the top word of each. */
	start = (uint8_t*)sbrk(2 * page);
	if (start == (void*)-1) {
		printf("SKIP sbrk(+2 pages): %s\n", strerror(errno));
		return 0;
	}
	programBreak = start + 2 * page;
	lowMarker = (uintptr_t*)(start + page) - 1;
	highMarker = (uintptr_t*)programBreak - 1;
	*lowMarker = kLowMarker;
	*highMarker = kHighMarker;

	/* Put an area of our own right after the break. */
	foreignAddress = programBreak;
	foreign = create_area("brk test foreign area", &foreignAddress,
		B_EXACT_ADDRESS, page, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	if (foreign < 0) {
		printf("SKIP create_area() at the break %p: %s\n", programBreak,
			strerror(foreign));
		return 0;
	}
	*(uintptr_t*)foreignAddress = kForeignMarker;

	snprintf(what, sizeof(what), "sbrk(0) is %p, the end of the data segment "
		"and not of the area after it", programBreak);
	check(sbrk(0) == programBreak, what);

	/* Growing must not take the foreign area over. */
	errno = 0;
	oldBreak = (uint8_t*)sbrk(page);
	snprintf(what, sizeof(what), "sbrk(+page) into the area after the break: "
		"%p, %s (want ENOMEM)", oldBreak, strerror(errno));
	check(oldBreak == (void*)-1 && errno == ENOMEM, what);

	/* Shrinking must shrink the data segment, not the foreign area. */
	oldBreak = (uint8_t*)sbrk(-(intptr_t)page);
	snprintf(what, sizeof(what), "sbrk(-page) returns the old break %p (got "
		"%p), the break is now %p", programBreak, oldBreak, sbrk(0));
	check(oldBreak == programBreak && sbrk(0) == start + page, what);
	check(*lowMarker == kLowMarker,
		"data below the new break survived the shrink");

	result = get_area_info(foreign, &foreignInfo);
	snprintf(what, sizeof(what), "the area after the break still exists, at "
		"%p, %zu bytes (%s)", result == B_OK ? foreignInfo.address : NULL,
		result == B_OK ? foreignInfo.size : (size_t)0, strerror(result));
	check(result == B_OK && foreignInfo.address == foreignAddress
		&& foreignInfo.size == page, what);
	if (result == B_OK) {
		check(*(uintptr_t*)foreignAddress == kForeignMarker,
			"the area after the break kept its contents");
	}

	/* The break can't go below the end of the image's data. */
	errno = 0;
	result = brk((void*)(dataEnd - 1));
	snprintf(what, sizeof(what), "brk() just below the end of the image's "
		"data (%p): %d, %s (want ENOMEM)", (void*)dataEnd, result,
		strerror(errno));
	check(result == -1 && errno == ENOMEM, what);

	delete_area(foreign);
	brk(start);

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
