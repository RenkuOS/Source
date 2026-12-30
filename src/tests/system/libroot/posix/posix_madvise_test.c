/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>


static int sFailures = 0;


static void
check(const char* what, int result, int expected)
{
	if (result != expected) {
		printf("FAIL: %s returned %d (%s), expected %d\n", what, result,
			strerror(result), expected);
		sFailures++;
	} else
		printf("ok: %s\n", what);
}


int
main()
{
	size_t pageSize = sysconf(_SC_PAGESIZE);
	size_t size = 16 * pageSize;
	unsigned char* area = (unsigned char*)mmap(NULL, size,
		PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (area == MAP_FAILED) {
		printf("FAIL: mmap: %s\n", strerror(errno));
		return 1;
	}
	memset(area, 0x5a, size);

	check("POSIX_MADV_NORMAL", posix_madvise(area, size, POSIX_MADV_NORMAL),
		0);
	check("POSIX_MADV_WILLNEED",
		posix_madvise(area, size, POSIX_MADV_WILLNEED), 0);

	// POSIX_MADV_DONTNEED must not discard the content.
	check("POSIX_MADV_DONTNEED",
		posix_madvise(area, size, POSIX_MADV_DONTNEED), 0);
	if (area[0] != 0x5a || area[size - 1] != 0x5a) {
		printf("FAIL: POSIX_MADV_DONTNEED changed the content\n");
		sFailures++;
	}

	// The madvise() extension MADV_FREE is accepted, as with glibc.
	check("MADV_FREE", posix_madvise(area, size, MADV_FREE), 0);

	// The same on pages that are no longer accessible (V8 discards pages
	// this way after making them inaccessible).
	mprotect(area, size, PROT_NONE);
	check("MADV_FREE on PROT_NONE", posix_madvise(area, size, MADV_FREE), 0);

	check("unknown advice", posix_madvise(area, size, 1000), EINVAL);
	check("negative advice", posix_madvise(area, size, -1), EINVAL);

	munmap(area, size);

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
