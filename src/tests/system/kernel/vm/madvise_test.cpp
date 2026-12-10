/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Tests MADV_FREE. */

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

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


static uint64
free_memory()
{
	system_info info;
	get_system_info(&info);
	return info.free_memory;
}


/*!	Makes commitments show in the free memory. With swap, that is the smaller
	of the RAM and the RAM plus swap pools, and only the latter counts
	commitments: a committed ballast as large as the swap makes it the smaller
	one.
	\return the ballast area to delete, 0 without swap, or an error if
		commitments don't show.
*/
static area_id
show_commitments()
{
	system_info info;
	get_system_info(&info);
	area_id ballast = 0;
	if (info.max_swap_pages > 0) {
		void* address;
		ballast = create_area("madvise ballast", &address, B_ANY_ADDRESS,
			info.max_swap_pages * B_PAGE_SIZE, B_NO_LOCK,
			B_READ_AREA | B_WRITE_AREA);
		if (ballast < 0)
			return ballast;
	}

	// probe that committing 1 MB shows
	const size_t kProbeSize = 256 * B_PAGE_SIZE;
	const int64 before = free_memory();
	void* address;
	area_id probe = create_area("madvise probe", &address, B_ANY_ADDRESS,
		kProbeSize, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	const int64 change = before - (int64)free_memory();
	delete_area(probe);
	if (probe < 0 || change < (int64)kProbeSize / 2
		|| change > (int64)kProbeSize * 2) {
		if (ballast > 0)
			delete_area(ballast);
		return B_ERROR;
	}
	return ballast;
}


/*!	Checks that the free memory changed by less than \a limit since
	\a before, if show_commitments() made commitments show.
*/
static void
check_commitment_kept(const char* test, area_id ballast, int64 before,
	int64 limit)
{
	if (ballast < 0) {
		printf("%s: commitments don't show in the free memory, unchecked\n",
			test);
		return;
	}
	const int64 change = (int64)free_memory() - before;
	if (change >= limit || change <= -limit) {
		fprintf(stderr, "%s: free memory changed by %lld\n", test,
			(long long)change);
	}
	CHECK(change < limit && change > -limit);
	if (ballast > 0)
		delete_area(ballast);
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


static volatile bool sSignalHandled;


static void
signal_handler(int)
{
	sSignalHandled = true;
}


/*!	The team's user area and the commpage are kernel areas: FREE must leave
	them alone. The kernel reads the user area when it handles a signal,
	which panicked once its page was freed.
*/
static void
test_free_kernel_areas()
{
	const char* const kNames[] = { "user area", "commpage" };
	for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
		area_info info;
		ssize_t cookie = 0;
		bool found = false;
		while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
			if (strcmp(info.name, kNames[i]) == 0) {
				found = true;
				break;
			}
		}
		if (!found) {
			printf("test_free_kernel_areas: no %s\n", kNames[i]);
			continue;
		}

		madvise(info.address, B_PAGE_SIZE, MADV_FREE);
		CHECK(ram_size(info.address) == info.ram_size);
	}

	sSignalHandled = false;
	signal(SIGUSR1, signal_handler);
	CHECK(kill(getpid(), SIGUSR1) == 0);
	CHECK(sSignalHandled);
	signal(SIGUSR1, SIG_DFL);
}


/*!	Locked areas keep their pages. */
static void
test_free_locked()
{
	const size_t kSize = 4 * B_PAGE_SIZE;
	void* address;
	area_id area = create_area("madvise locked", &address, B_ANY_ADDRESS,
		kSize, B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA);
	CHECK(area >= 0);
	if (area < 0)
		return;
	memset(address, 0xab, kSize);

	CHECK(madvise(address, kSize, MADV_FREE) == 0);
	CHECK(ram_size(address) == kSize);
	CHECK(all_bytes(address, kSize, 0xab));

	delete_area(area);
}


/*!	Without a source, memory that doesn't overcommit commits all readable
	offsets: FREE on read-only pages must not take their commitment back, as
	a read puts the pages there again. A kernel with assertions panics once
	the commitment drops below the cache's page count.
*/
static void
test_free_readonly_commitment()
{
	const size_t kReadOnlySize = 1024 * B_PAGE_SIZE;
	const size_t kSize = kReadOnlySize + B_PAGE_SIZE;
	uint8* address = (uint8*)map_anonymous(kSize, PROT_READ | PROT_WRITE,
		MAP_PRIVATE);
	memset(address, 0xab, kSize);
	CHECK(mprotect(address, kReadOnlySize, PROT_READ) == 0);

	const area_id ballast = show_commitments();
	const int64 before = free_memory();
	for (int i = 0; i < 8; i++) {
		CHECK(madvise(address, kReadOnlySize, MADV_FREE) == 0);
		// read faults put the pages into the cache again
		CHECK(all_bytes(address, kReadOnlySize, 0));
	}
	// each round used to free the pages' commitment once more
	check_commitment_kept("test_free_readonly_commitment", ballast, before,
		2 * kReadOnlySize);
	CHECK(all_bytes(address + kReadOnlySize, B_PAGE_SIZE, 0xab));

	munmap(address, kSize);
}


int
main()
{
	test_free();
	test_free_kernel_areas();
	test_free_locked();
	test_free_readonly_commitment();

	if (sFailures != 0) {
		printf("madvise_test: %d failure(s)\n", sFailures);
		return 1;
	}

	printf("madvise_test: all tests passed\n");
	return 0;
}
