/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Tests MADV_FREE. */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include <OS.h>


static int sFailures = 0;

#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, \
				#condition); \
			sFailures++; \
		} \
	} while (false)


static size_t
ram_size(void* address)
{
	area_info info;
	if (get_area_info(area_for(address), &info) != B_OK)
		return (size_t)-1;
	return info.ram_size;
}


static bool
all_bytes(const void* address, size_t size, uint8 value)
{
	const uint8* bytes = (const uint8*)address;
	for (size_t i = 0; i < size; i++) {
		if (bytes[i] != value)
			return false;
	}
	return true;
}


static void*
map_anonymous(size_t size, int protection, int flags)
{
	void* address = mmap(NULL, size, protection, flags | MAP_ANONYMOUS, -1, 0);
	if (address == MAP_FAILED) {
		fprintf(stderr, "mmap failed: %s\n", strerror(errno));
		exit(1);
	}
	return address;
}


static void
test_free()
{
	const size_t kSize = 32 * B_PAGE_SIZE;
	void* address = map_anonymous(kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE);
	memset(address, 0xab, kSize);
	CHECK(madvise(address, kSize, MADV_FREE) == 0);
	CHECK(ram_size(address) == 0);
	CHECK(all_bytes(address, kSize, 0));
	munmap(address, kSize);
}


int
main()
{
	test_free();

	if (sFailures != 0) {
		printf("madvise_test: %d failure(s)\n", sFailures);
		return 1;
	}

	printf("madvise_test: all tests passed\n");
	return 0;
}
