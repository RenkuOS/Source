/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include <OS.h>


int
main()
{
	void* base = NULL;
	const size_t initialSize = 4 * B_PAGE_SIZE;
	area_id area = create_area("resize_zero_test", &base, B_ANY_ADDRESS,
		initialSize, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	if (area < 0) {
		fprintf(stderr, "create_area failed: %s\n", strerror(area));
		return 1;
	}

	// 1. Plain area without page_protections: resize_area(0) -> B_BAD_VALUE.
	status_t status = resize_area(area, 0);
	if (status != B_BAD_VALUE) {
		fprintf(stderr,
			"FAIL: resize_area(0) on plain area returned %s "
			"(expected B_BAD_VALUE)\n", strerror(status));
		delete_area(area);
		return 1;
	}

	// 2. Allocate per-page protections via sub-range mprotect(), then verify
	// resize_area(0) returns B_BAD_VALUE instead of B_OK and leaves the area
	// size and per-page protections intact.
	if (mprotect((uint8*)base + B_PAGE_SIZE, B_PAGE_SIZE, PROT_READ) != 0) {
		perror("mprotect");
		delete_area(area);
		return 1;
	}

	status = resize_area(area, 0);
	if (status != B_BAD_VALUE) {
		fprintf(stderr,
			"FAIL: resize_area(0) with page_protections returned %s "
			"(expected B_BAD_VALUE)\n", strerror(status));
		delete_area(area);
		return 1;
	}

	// 3. Verify area metadata and page_protections remain intact.
	area_info info;
	status = get_area_info(area, &info);
	if (status != B_OK || info.size != initialSize) {
		fprintf(stderr, "FAIL: area size changed after failed resize(0)\n");
		delete_area(area);
		return 1;
	}

	if (mprotect((uint8*)base + B_PAGE_SIZE, B_PAGE_SIZE,
			PROT_READ | PROT_WRITE) != 0) {
		perror("mprotect restore");
		delete_area(area);
		return 1;
	}

	memset(base, 0x5a, initialSize);

	status = delete_area(area);
	if (status != B_OK) {
		fprintf(stderr, "FAIL: delete_area failed: %s\n", strerror(status));
		return 1;
	}

	printf("PASS: resize_area_zero_test\n");
	return 0;
}
